---------------------------- MODULE M4RamTrial ----------------------------
EXTENDS Naturals, Sequences

\* One dual-boot M4 resume request. M3bDataBoot covers QFD2/QFD3 restoration,
\* the persistent header protocol and launchd. Model sizes in 4 KiB pages.
Pages == 10 * 1024 * 256
Sources == {"Original", "Configured"}
Initial == [Original |-> "SeedA", Configured |-> "SeedB", UFS |-> "OverlayA", RAM |-> "Empty"]
EmptyStats == [resident |-> 0, wr |-> 0, fail |-> 0, commits |-> 0]
PackFaults == {"StageFailed", "LongArgs", "PackFailed", "ManifestFailed", "PresetLab"}
ConfiguredFaults == {"WrongRamUUID", "SameIdentity", "SameFile", "MissingBinding",
                     "NoSeedReport", "WrongDelta", "Restaged"}
SeedFaults == {"WrongRamSeed", "SeedChanged", "MissingSeed", "DuplicateSeed",
               "WrongFirst", "WrongLast", "OneSample", "LaunchGap"}
CommonFaults == {"WrongSize", "WrongUUID", "WrongStore", "DuplicateArg", "Reset", "InitEmpty",
                 "NoWrite", "ZeroCopy", "ShortWrite", "ShortThenFull", "StaleLog"}
RamFaults == {"NoDisplay", "NoDelta", "TooBrief", "ShortBefore", "ShortAfter", "DigestMismatch",
              "MissingMode", "ModeChanged", "SwapOnRam", "NoPageTable", "PageLimit", "MissingRow",
              "NoResident", "StoreActivity", "MissingCounter", "GrowFailure", "DecodeFailure",
              "WrongLab", "WrongStoreAfter"}

\* The manifest, selected volume, q8b-ram switch and data-persist value
\* vary independently. FALSE for ram means the switch is absent.
VARIABLES trial, source, ram, persist, fault, span, phase, target, media, before, stats, accepted
\* Generations of BOOT_XNU.FLAG and trial.json, and the driver's pre-write identity.
VARIABLES flag, manifest, bootSeed
\* The package writer checks one immutable snapshot of both sidecars.
VARIABLES trace, components, hashes
BootLogFiles == {"BootLogProgram", "BootLogJob"}
AccountFiles == {"AccountProgram", "AccountJob"}
LoginLogFiles == {"LoginLogProgram", "LoginLogJob"}
ProbeFiles == BootLogFiles \cup AccountFiles \cup LoginLogFiles
\* Per-program CDHash multiplicity: 2 means two or more. Track any foreign entry.
HashCounts == [bootlog : 0..2, account : 0..2, loginlog : 0..2, other : BOOLEAN]
NoHashes == [bootlog |-> 0, account |-> 0, loginlog |-> 0, other |-> FALSE]
Profiles ==
    [None       |-> [files |-> {}, hashes |-> NoHashes],
     Activation |-> [files |-> BootLogFiles, hashes |-> [NoHashes EXCEPT !.bootlog = 1]],
     Login      |-> [files |-> AccountFiles, hashes |-> [NoHashes EXCEPT !.account = 1]],
     Auth       |-> [files |-> AccountFiles \cup LoginLogFiles,
                     hashes |-> [NoHashes EXCEPT !.account = 1, !.loginlog = 1]]]
TraceModes == DOMAIN Profiles

\* Check each helper independently against the mode table used by the invariants.
ProbeMatches(files, count, selected) ==
    /\ components \cap files = (IF selected THEN files ELSE {})
    /\ count = (IF selected THEN 1 ELSE 0)
RuntimeMatches ==
    /\ (trace # "None" => trial) /\ ~hashes.other
    /\ ProbeMatches(BootLogFiles, hashes.bootlog, trace = "Activation")
    /\ ProbeMatches(AccountFiles, hashes.account, trace \in {"Login", "Auth"})
    /\ ProbeMatches(LoginLogFiles, hashes.loginlog, trace = "Auth")
request == <<trial, source, ram, persist, fault, span, trace, components, hashes>>
vars == <<request, phase, target, media, before, stats, accepted, flag, manifest, bootSeed>>
ResidentLimit == (IF span >= 11 * 1024 THEN 3 ELSE 2) * 1024 * 256
SpanCases == IF span = 12256 THEN {"SmallBoard", "LostExclusion", "OversizedCompressor"} ELSE {}
ModeOK == IF trial THEN ram /\ persist = 0 ELSE ~ram /\ persist = 2 /\ source = "Original"
Cases ==
    IF ~ModeOK \/ (~trial /\ trace # "None") THEN {"OK"}
    ELSE {"OK"} \cup CommonFaults \cup PackFaults \cup SpanCases
         \cup (IF trial THEN RamFaults \cup SeedFaults ELSE {"StoreRefused", "NoCommit"})
         \cup (IF source = "Configured" THEN ConfiguredFaults ELSE {})

Init ==
    /\ trial \in BOOLEAN /\ source \in Sources /\ ram \in BOOLEAN /\ persist \in 0..2
    /\ trace \in TraceModes
    /\ span \in (IF trial THEN {6144, 12256} ELSE {6144})
    /\ fault \in Cases
    \* RuntimeMatches depends only on trial and the sidecars for each mode.
    \* Exhaust them once per backend, then use complete profiles for storage faults.
    /\ IF ModeOK /\ source = "Original" /\ span = 6144 /\ fault = "OK"
       THEN /\ components \in SUBSET ProbeFiles /\ hashes \in HashCounts
       ELSE /\ components = Profiles[trace].files /\ hashes = Profiles[trace].hashes
    /\ phase = "Inspect" /\ target = "None" /\ media = Initial
    /\ flag = "Previous" /\ manifest = "Previous" /\ bootSeed = "Empty"
    /\ before = "Missing" /\ stats = EmptyStats /\ accepted = FALSE

LogicalPages == IF fault = "WrongSize" THEN Pages - 1 ELSE Pages
OriginalUUID == IF fault = "WrongUUID" THEN "Other" ELSE "Kernel"
RamUUID == IF fault = "WrongRamUUID" THEN "Other" ELSE OriginalUUID
RamIdentity == IF fault = "SameIdentity" THEN Initial.Original ELSE Initial[source]
RamFileHash == IF fault = "SameFile" THEN "Original" ELSE source
StoreSeed == IF fault = "WrongStore" THEN "SeedB" ELSE "SeedA"
StoreAfter == IF fault = "WrongStoreAfter" THEN "SeedB" ELSE StoreSeed
LoginTrace == trace \in {"Login", "Auth"}
NeedsLab == source = "Configured" /\ LoginTrace
Lab == IF fault = "WrongLab" THEN ~NeedsLab ELSE NeedsLab
\* Final ASCII length includes any lab argument.
ArgBytes == IF fault = "LongArgs" THEN 991 ELSE 990
Packable ==
    /\ ModeOK /\ RuntimeMatches /\ LogicalPages = Pages /\ OriginalUUID = "Kernel"
    /\ ArgBytes <= 990 /\ fault \notin {"StageFailed", "PackFailed", "PresetLab"}
    /\ IF source = "Configured"
       THEN /\ trial /\ RamUUID = OriginalUUID /\ RamIdentity # Initial.Original /\ RamFileHash # "Original"
            /\ fault \notin {"MissingBinding", "NoSeedReport", "WrongDelta"}
            /\ Lab = LoginTrace
       ELSE ~Lab
    /\ fault \notin ({"DuplicateArg", "Reset", "InitEmpty"} \cup SpanCases)
    /\ (trial => fault \notin {"NoDisplay", "NoDelta", "TooBrief", "SwapOnRam"})

\* Invalidate the previous manifest before staging or packing. A failed
\* attempt still reaches Select, even if the old payload remains intact.
Inspect ==
    /\ phase = "Inspect"
    /\ manifest' = "Missing"
    /\ flag' = IF Packable THEN "Current" ELSE flag
    /\ phase' = IF flag' = "Current" THEN "Commit" ELSE "Select"
    /\ UNCHANGED <<target, media, before, stats, accepted, bootSeed>>

Commit ==
    /\ phase = "Commit"
    /\ manifest' = IF fault = "ManifestFailed" THEN manifest ELSE "Current"
    /\ phase' = "Select"
    /\ UNCHANGED <<flag, target, media, before, stats, accepted, bootSeed>>

\* The consumer can compare the file pair but cannot infer its freshness.
Selectable == manifest # "Missing" /\ manifest = flag
Select ==
    /\ phase = "Select"
    /\ before' = IF Selectable /\ trial /\ fault # "ShortBefore" THEN media.UFS ELSE "Missing"
    /\ phase' = IF Selectable /\ StoreSeed = media.Original /\ fault # "Restaged"
                   /\ (~trial \/ before' # "Missing") THEN "Open" ELSE "Done"
    /\ UNCHANGED <<flag, manifest, target, media, stats, accepted, bootSeed>>

\* Check the effective native store mode independently of the manifest.
\* A refused persistent open cannot select the writable RAM disk.
NativeMode == IF fault = "ModeChanged" THEN 2 ELSE persist
OtherSeed(seed) == IF seed = "SeedA" THEN "SeedB" ELSE "SeedA"
Open ==
    /\ phase = "Open"
    /\ target' = CASE ram /\ LogicalPages = Pages /\ NativeMode = 0
                          /\ fault \notin {"MissingMode", "NoPageTable", "SwapOnRam"} -> "RAM"
                   [] ~ram /\ NativeMode = 2 /\ fault # "StoreRefused" -> "UFS"
                   [] OTHER -> "None"
    /\ phase' = IF target' = "None" THEN "Done" ELSE "Run"
    /\ IF target' = "RAM"
       THEN /\ bootSeed' = IF fault = "WrongRamSeed" THEN OtherSeed(media[source]) ELSE media[source]
            /\ media' = [media EXCEPT !.RAM = bootSeed']
            /\ stats' = [stats EXCEPT !.resident = IF fault = "PageLimit" THEN ResidentLimit - 1 ELSE 1]
       ELSE UNCHANGED <<media, stats, bootSeed>>
    /\ UNCHANGED <<before, accepted>>

\* Charge a full page per successful allocation as a conservative bound.
\* A page whose compressed replacement needs a larger bucket is published
\* only after the replacement fits. Both faults use the first write as data.
\* The media marker records the latest nonempty transfer. fail is cumulative.
WriteCount == IF fault = "NoWrite" THEN 0 ELSE 2
AtLimit == target = "RAM" /\ stats.resident >= ResidentLimit
ReplacementFailed == fault \in {"GrowFailure", "DecodeFailure"} /\ stats.wr = 1
Copied == CASE AtLimit \/ ReplacementFailed \/ fault = "ZeroCopy" -> 0
            [] fault = "ShortWrite" /\ stats.wr = 1 -> 2048
            [] fault = "ShortThenFull" /\ stats.wr = 0 -> 2048
            [] OTHER -> 4096
Write ==
    /\ phase = "Run" /\ stats.wr < WriteCount
    /\ media' = IF Copied = 0 THEN media
                ELSE [media EXCEPT ![target] = IF Copied = 4096 THEN "Written" ELSE "Partial"]
    /\ stats' = [stats EXCEPT
           !.resident = IF target = "RAM" /\ Copied > 0 THEN @ + 1 ELSE @,
           !.wr = @ + 1,
           !.fail = IF Copied # 4096 THEN @ + 1 ELSE @,
           !.commits = IF target = "UFS" /\ Copied = 4096 /\ fault # "NoCommit" THEN @ + 1 ELSE @]
    /\ UNCHANGED <<phase, target, before, accepted, bootSeed>>

\* Retain the seed witness, final counters and selected backend across reboot.
Reboot ==
    /\ phase = "Run" /\ stats.wr = WriteCount /\ phase' = "Verify"
    /\ media' = [media EXCEPT !.RAM = "Empty"]
    /\ UNCHANGED <<target, before, stats, accepted, bootSeed>>

After == CASE fault = "ShortAfter" -> "Missing"
           [] fault = "DigestMismatch" -> "Different"
           [] OTHER -> media.UFS
NativeIdle == target = "RAM" /\ stats.commits = 0 /\ fault \notin {"StoreActivity", "MissingCounter"}
\* Each retained launchd slot contains a sequence of seed rows. In particular,
\* an incorrect middle slot can be followed by a correct final snapshot.
LaunchSamples ==
    LET row == <<bootSeed>>
        wrong == <<OtherSeed(bootSeed)>>
    IN CASE fault = "OneSample" -> <<row>>
         [] fault = "LaunchGap" -> <<row, <<"NoLaunchd">>, row>>
         [] fault = "WrongFirst" -> <<wrong, row, row>>
         [] fault = "WrongLast" -> <<row, row, wrong>>
         [] fault = "SeedChanged" -> <<row, wrong, row>>
         [] fault = "MissingSeed" -> <<row, <<>>, row>>
         [] fault = "DuplicateSeed" -> <<row, <<bootSeed, bootSeed>>, row>>
         [] OTHER -> IF span = 6144 THEN <<row, row>> ELSE <<row, row, row>>
SeedEvidence ==
    /\ Len(LaunchSamples) >= 2
    /\ \A i \in DOMAIN LaunchSamples : LaunchSamples[i] = <<RamIdentity>>
RamEvidence ==
    /\ NativeIdle /\ before # "Missing" /\ After = before /\ StoreAfter = Initial.Original
    /\ SeedEvidence
    /\ fault # "MissingRow" /\ (IF fault = "NoResident" THEN 0 ELSE stats.resident) > 0
    /\ stats.wr > 0 /\ stats.fail = 0
Verify ==
    /\ phase = "Verify" /\ phase' = "Done"
    /\ accepted' = (fault # "StaleLog" /\
          IF trial THEN RamEvidence ELSE target = "UFS" /\ stats.commits > 0 /\ stats.fail = 0)
    /\ UNCHANGED <<target, media, before, stats, bootSeed>>

Next ==
    /\ UNCHANGED request
    /\ (Inspect \/ Commit \/ Select
        \/ (UNCHANGED <<flag, manifest>> /\ (Open \/ Write \/ Reboot \/ Verify))
        \/ (phase = "Done" /\ UNCHANGED vars))
Spec == Init /\ [][Next]_vars /\ WF_vars(phase # "Done" /\ Next)

TypeOK ==
    /\ trial \in BOOLEAN /\ source \in Sources /\ ram \in BOOLEAN /\ persist \in 0..2
    /\ trace \in TraceModes /\ components \in SUBSET ProbeFiles /\ hashes \in HashCounts
    /\ span \in {6144, 12256} /\ fault \in Cases
    /\ phase \in {"Inspect", "Commit", "Select", "Open", "Run", "Verify", "Done"}
    /\ flag \in {"Previous", "Current"} /\ manifest \in {"Previous", "Missing", "Current"}
    /\ bootSeed \in {"Empty", "SeedA", "SeedB"}
    /\ target \in {"None", "RAM", "UFS"} /\ accepted \in BOOLEAN
    /\ media \in [DOMAIN Initial -> {"SeedA", "SeedB", "OverlayA", "Empty", "Partial", "Written"}]
    /\ before \in {"Missing", "OverlayA"} /\ stats.resident \in 0..ResidentLimit
    /\ stats.wr \in 0..2 /\ stats.fail \in 0..stats.wr /\ stats.commits \in 0..stats.wr

Exclusive ==
    /\ (fault \in SpanCases => target = "None")
    /\ (target = "RAM" => stats.resident + 4096 * 256 <= span * 256)
    /\ (phase = "Open" =>
          IF trial THEN ram /\ persist = 0 /\ before = Initial.UFS
          ELSE ~ram /\ persist = 2 /\ source = "Original")
    /\ (target = "RAM" => trial /\ ram /\ persist = 0 /\ NativeMode = 0 /\ LogicalPages = 2621440)
    /\ (target = "UFS" => ~trial /\ ~ram /\ persist = 2 /\ source = "Original")
    /\ (phase \in {"Run", "Verify"} => target # "None")
    /\ (fault \in {"StoreRefused", "MissingMode", "ModeChanged", "SwapOnRam", "NoPageTable"} => target = "None")

RuntimeExpected ==
    /\ (trial \/ trace = "None")
    /\ components = Profiles[trace].files /\ hashes = Profiles[trace].hashes
RuntimeIsolation ==
    /\ (phase = "Inspect" => RuntimeMatches = RuntimeExpected)
    /\ (target = "UFS" => components = {} /\ trace = "None" /\ hashes = NoHashes)
    /\ (phase = "Open" \/ target # "None" =>
          RuntimeExpected /\ (trace # "None" => trial /\ ram /\ persist = 0))

FreshManifest ==
    /\ (phase # "Inspect" => manifest # "Previous")
    /\ (phase = "Commit" => flag = "Current" /\ manifest = "Missing")
    /\ (manifest = "Current" => flag = "Current" /\ RuntimeExpected /\ ArgBytes <= 990)
    /\ (phase \in {"Select", "Done"} /\ fault \in PackFaults =>
          /\ flag = (IF fault = "ManifestFailed" THEN "Current" ELSE "Previous")
          /\ manifest = "Missing" /\ ~Selectable /\ target = "None" /\ ~accepted)
    /\ (phase = "Open" \/ target # "None" => manifest = "Current" /\ Selectable)

SeedBinding ==
    /\ (manifest = "Current" =>
          /\ OriginalUUID = "Kernel" /\ RamUUID = "Kernel" /\ RamIdentity = Initial[source]
          /\ (source = "Configured" => trial /\ RamFileHash # "Original" /\ RamIdentity # Initial.Original)
          /\ Lab = (source = "Configured" /\ AccountFiles \subseteq components))
    /\ (phase = "Open" \/ target # "None" => StoreSeed = Initial.Original /\ fault # "Restaged")
    /\ (target # "RAM" => bootSeed = "Empty")
    /\ (accepted /\ trial =>
          /\ StoreAfter = Initial.Original /\ bootSeed = Initial[source]
          /\ Len(LaunchSamples) >= 2
          /\ LaunchSamples = [i \in DOMAIN LaunchSamples |-> <<bootSeed>>])
    \* These failures must be observed at verification, never rejected at pack time.
    /\ (phase = "Done" /\ fault \in SeedFaults =>
          target = "RAM" /\ stats.wr = 2 /\ ~SeedEvidence /\ ~accepted)

Isolation ==
    /\ media.Original = Initial.Original /\ media.Configured = Initial.Configured
    /\ (trial \/ ram \/ source = "Configured" => media.UFS = Initial.UFS /\ stats.commits = 0)
    /\ (phase = "Run" /\ target = "RAM" /\ stats.wr = 0 => media.RAM = bootSeed)
    /\ (phase # "Run" \/ target # "RAM" => media.RAM = "Empty")

WriteEvidence ==
    /\ (phase = "Run" /\ stats.wr > 0 /\ stats.fail = 0 => media[target] = "Written")
    /\ (phase = "Run" /\ fault \in {"GrowFailure", "DecodeFailure"} /\ stats.wr = 2 =>
          media.RAM = "Written" /\ stats.resident = 2 /\ stats.fail = 1)
    /\ (phase = "Verify" => stats.wr = WriteCount)
    /\ (phase = "Done" /\ RuntimeMatches /\ trial /\ ram /\ persist = 0 =>
          CASE fault = "NoWrite" -> target = "RAM" /\ stats.wr = 0
            [] fault = "ZeroCopy" -> stats.wr = 2 /\ stats.fail = 2
            [] fault \in {"ShortWrite", "ShortThenFull", "PageLimit"} -> stats.wr = 2 /\ stats.fail = 1
            [] OTHER -> TRUE)

Acceptance ==
    /\ (accepted => phase = "Done" /\ stats.wr > 0 /\ stats.fail = 0)
    /\ (accepted /\ trial => target = "RAM" /\ stats.resident > 0 /\ before = After)
    /\ (accepted /\ ~trial => target = "UFS" /\ stats.commits > 0)
    /\ (phase = "Done" => accepted =
          (RuntimeExpected /\ fault = "OK" /\ ((trial /\ ram /\ persist = 0) \/
                           (~trial /\ ~ram /\ persist = 2 /\ source = "Original"))))

Resolves == <>(phase = "Done")
=============================================================================
