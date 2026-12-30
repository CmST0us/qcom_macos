---------------------------- MODULE RamDataTrial ----------------------------
EXTENDS Naturals, Sequences

\* One data-resume request, or two successive cold boots for signin.
\* PersistentDataBoot covers QFD2/QFD3 restoration,
\* the persistent header protocol and launchd. Model sizes in 4 KiB pages.
Pages == 10 * 1024 * 256
Sources == {"Original", "Configured", "FirstInstall"}
Sessions == {"setup", "persistent", "signin"}
Initial == [Original |-> "SeedA", Configured |-> "SeedB", FirstInstall |-> "SeedB",
            UFS |-> "OverlayA", RAM |-> "Empty"]
EmptyStats == [resident |-> 0, wr |-> 0, fail |-> 0, commits |-> 0]
PackFaults == {"StageFailed", "LongArgs", "PackFailed", "ManifestFailed", "PresetLab"}
ConfiguredFaults == {"WrongRamUUID", "SameIdentity", "SameFile", "MissingBinding",
                     "NoSeedReport", "WrongDelta", "Restaged"}
SeedFaults == {"WrongRamSeed", "SeedChanged", "MissingSeed", "DuplicateSeed",
               "WrongFirst", "WrongLast", "OneSample", "LaunchGap"}
CommonFaults == {"WrongSize", "WrongUUID", "WrongStore", "DuplicateArg", "Reset", "InitEmpty",
                 "NoWrite", "ZeroCopy", "ShortWrite", "ShortThenFull", "StaleLog"}
TimedFaults == {"NoDisplay", "NoDelta", "TooBrief", "ShortBefore", "ShortAfter", "WrongLab",
                "WrongStoreAfter", "MissingMode", "ModeChanged"}
RamFaults == {"DigestMismatch", "SwapOnRam", "NoPageTable", "PageLimit", "MissingRow",
              "NoResident", "StoreActivity", "MissingCounter", "GrowFailure", "DecodeFailure",
              "WrongRamTrace"}
SigninArgsFaults == {"InitProfile", "NoFua", "NoUart", "NoKernel", "NoPolicy", "TooLong",
                     "WrongShot", "WrongCompressor", "RamMetadata", "WrongUfsTrace", "AutoLogin",
                     "MissingSignin", "WrongDelta", "RamSwitchOff", "NoHid", "NoNetwork"}
HeaderFaults == {"Uninitialized", "EmptyBitmap", "BadHeader", "ZeroGeneration"}
SigninRunFaults == {"UnchangedDigest", "WrongGenerationAfter", "WrongAccount", "LabAccount",
                    "NoLoginSummary", "LoginFailure", "RamSample", "WrongFlow", "NoDesktop",
                    "Unobserved", "SameBoot", "RawVolumeError", "LateDesktop",
                    "OtherSession", "LateAuth"}
\* Each capture can pass on its own. Only the ordered pair exposes these faults.
PairFaults == {"DigestGap", "Rollback", "SeedGap", "UuidGap", "GenerationGap", "BootGap",
               "BootReplay", "OrderGap", "TagReplay", "LogReplay", "OtherUser"}

\* The session, selected volume, q8b-ram switch and data-persist value
\* vary independently. FALSE for ram means the switch is absent.
VARIABLES session, source, ram, persist, defect, injectAt, span, phase, target, media, before, stats, accepted
\* Retain only the first verified signin capture across the cold boot.
VARIABLE history
trial == session = "setup"
signin == session = "signin"
Round == Len(history) + 1
fault == IF Round = injectAt THEN defect ELSE "OK"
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
TraceAllowed ==
    /\ IF signin THEN trace = "Auth" ELSE trial \/ trace = "None"
    /\ (source = "FirstInstall" => trial /\ trace \in {"Login", "Auth"})
RuntimeMatches ==
    /\ TraceAllowed /\ ~hashes.other
    /\ ProbeMatches(BootLogFiles, hashes.bootlog, trace = "Activation")
    /\ ProbeMatches(AccountFiles, hashes.account, trace \in {"Login", "Auth"})
    /\ ProbeMatches(LoginLogFiles, hashes.loginlog, trace = "Auth")
request == <<session, source, ram, persist, defect, injectAt, span, trace, components, hashes>>
vars == <<request, history, phase, target, media, before, stats, accepted, flag, manifest, bootSeed>>
ResidentLimit == (IF span >= 11 * 1024 THEN 3 ELSE 2) * 1024 * 256
SpanCases == IF span = 12256 THEN {"SmallBoard", "LostExclusion", "OversizedCompressor"} ELSE {}
ModeOK == IF trial THEN ram /\ persist = 0
          ELSE /\ ~ram /\ persist = 2 /\ source = "Original"
               /\ span = (IF signin THEN 12256 ELSE 6144)
Cases ==
    IF ~ModeOK \/ ~TraceAllowed THEN {"OK"}
    ELSE {"OK"} \cup CommonFaults \cup PackFaults \cup SpanCases
         \cup (IF trial \/ signin THEN TimedFaults ELSE {})
         \cup (IF trial THEN RamFaults \cup SeedFaults ELSE {"StoreRefused", "NoCommit"})
         \cup (IF signin THEN SigninArgsFaults \cup HeaderFaults \cup SigninRunFaults
                               \cup PairFaults \cup {"Restaged"} ELSE {})
         \cup (IF source # "Original" THEN ConfiguredFaults ELSE {})
InjectionRounds ==
    CASE defect \in PairFaults -> {2}
      [] signin /\ defect # "OK" /\ defect \notin PairFaults -> {1, 2}
      [] OTHER -> {1}

Init ==
    /\ session \in Sessions /\ source \in Sources /\ ram \in BOOLEAN /\ persist \in 0..2
    /\ trace \in TraceModes
    /\ span \in {6144, 12256}
    /\ defect \in Cases /\ injectAt \in InjectionRounds
    \* Exhaust sidecars once per session, then use complete profiles for storage faults.
    /\ IF ModeOK /\ source = "Original" /\ (~trial \/ span = 6144) /\ defect = "OK"
       THEN /\ components \in SUBSET ProbeFiles /\ hashes \in HashCounts
       ELSE /\ components = Profiles[trace].files /\ hashes = Profiles[trace].hashes
    /\ history = <<>> /\ media = Initial
    /\ phase = "Inspect" /\ target = "None" /\ flag = "Previous" /\ manifest = "Previous"
    /\ bootSeed = "Empty" /\ before = "Missing" /\ stats = EmptyStats /\ accepted = FALSE

LogicalPages == IF fault = "WrongSize" THEN Pages - 1 ELSE Pages
OriginalUUID == IF fault = "WrongUUID" THEN "Other" ELSE "Kernel"
RamUUID == IF fault = "WrongRamUUID" THEN "Other" ELSE OriginalUUID
RamIdentity == IF fault = "SameIdentity" THEN Initial.Original ELSE Initial[source]
RamFileHash == IF fault = "SameFile" THEN "Original" ELSE source
StoreSeed == IF fault = "WrongStore" THEN "SeedB" ELSE "SeedA"
StoreAfter == IF fault = "WrongStoreAfter" THEN "SeedB" ELSE StoreSeed
Generation == IF fault = "ZeroGeneration" THEN 0 ELSE 1
GenerationAfter == IF fault = "WrongGenerationAfter" THEN Generation + 1 ELSE Generation
Initialized == Generation > 0 /\ fault \notin {"Uninitialized", "EmptyBitmap", "BadHeader"}
LoginTrace == trace \in {"Login", "Auth"}
LoginSelector ==
    IF signin THEN (IF fault = "WrongUfsTrace" THEN 1 ELSE 2)
    ELSE CASE fault = "WrongRamTrace" -> 2
           [] LoginTrace /\ fault # "WrongRamTrace" -> 1
           [] OTHER -> 0
NeedsLab == source = "Configured" /\ LoginTrace
Lab == IF fault = "WrongLab" THEN ~NeedsLab ELSE NeedsLab
Seconds == CASE fault = "TooBrief" -> 99 [] fault = "TooLong" -> 1441 [] OTHER -> 100
Resume == fault # "InitProfile"
Fua == fault # "NoFua"
SigninArgs ==
    /\ Resume /\ Fua /\ LoginSelector = 2 /\ Seconds <= 1440
    /\ fault \notin {"NoUart", "NoHid", "NoNetwork", "NoKernel", "NoPolicy", "MissingSignin"}
    /\ fault \notin {"WrongDelta", "WrongShot", "WrongCompressor", "RamSwitchOff", "RamMetadata", "AutoLogin"}
\* Final ASCII length includes any lab argument.
ArgBytes == IF fault = "LongArgs" THEN 991 ELSE 990
Packable ==
    /\ ModeOK /\ RuntimeMatches /\ LogicalPages = Pages /\ OriginalUUID = "Kernel"
    /\ ArgBytes <= 990 /\ fault \notin {"StageFailed", "PackFailed", "PresetLab"}
    /\ IF source # "Original"
       THEN /\ trial /\ RamUUID = OriginalUUID /\ RamIdentity # Initial.Original /\ RamFileHash # "Original"
            /\ fault \notin {"MissingBinding", "NoSeedReport", "WrongDelta"}
            /\ Lab = (source = "Configured" /\ LoginTrace)
       ELSE ~Lab
    /\ fault \notin ({"DuplicateArg", "Reset", "InitEmpty"} \cup SpanCases)
    /\ (trial \/ signin => Seconds >= 100 /\ fault \notin {"NoDisplay", "NoDelta"})
    /\ (trial => LoginSelector # 2 /\ fault # "SwapOnRam")
    /\ (signin => SigninArgs)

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
ReadBefore == CASE fault = "ShortBefore" -> "Missing"
                [] fault = "DigestGap" -> "Different"
                [] OTHER -> media.UFS
Select ==
    /\ phase = "Select"
    /\ before' = IF Selectable /\ (trial \/ signin) THEN ReadBefore ELSE "Missing"
    /\ phase' = IF Selectable /\ Initialized /\ StoreSeed = media.Original /\ fault # "Restaged"
                   /\ (trial \/ signin => before' # "Missing") THEN "Open" ELSE "Done"
    /\ UNCHANGED <<flag, manifest, target, media, stats, accepted, bootSeed>>

\* Check the effective native store mode independently of the manifest.
\* A refused persistent open cannot select the writable RAM disk.
NativeMode == IF fault = "ModeChanged" THEN 2 - persist ELSE persist
OtherSeed(seed) == IF seed = "SeedA" THEN "SeedB" ELSE "SeedA"
Open ==
    /\ phase = "Open"
    /\ target' = CASE ram /\ LogicalPages = Pages /\ NativeMode = 0
                          /\ fault \notin {"MissingMode", "NoPageTable", "SwapOnRam"} -> "RAM"
                   [] ~ram /\ NativeMode = 2 /\ fault \notin {"MissingMode", "StoreRefused"} -> "UFS"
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
Written == IF Round = 1 THEN "Written" ELSE "WrittenAgain"
Write ==
    /\ phase = "Run" /\ stats.wr < WriteCount
    /\ media' = IF Copied = 0 THEN media
                ELSE [media EXCEPT ![target] = IF Copied = 4096 THEN Written ELSE "Partial"]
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
           [] fault = "UnchangedDigest" -> before
           [] fault = "Rollback" -> Initial.UFS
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

\* A second, independently valid capture can come from a different store.
\* Compare its reported identity in addition to each boot's local header checks.
Capture ==
    [identity |-> [seed |-> IF fault = "SeedGap" THEN "SeedB" ELSE StoreAfter,
                   uuid |-> IF fault = "UuidGap" THEN "Other" ELSE OriginalUUID,
                   generation |-> IF fault = "GenerationGap" THEN 2 ELSE GenerationAfter],
     start |-> before, finish |-> After,
     bootIn |-> IF fault = "BootGap" THEN 4 ELSE Round,
     bootOut |-> CASE fault = "SameBoot" -> Round
                   [] fault = "BootReplay" -> 1
                   [] OTHER -> Round + 1,
     order |-> IF fault = "OrderGap" THEN "Other" ELSE "Original",
     tag |-> IF fault = "TagReplay" THEN 1 ELSE Round,
     logId |-> IF fault = "LogReplay" THEN 1 ELSE Round,
     account |-> CASE fault = "LabAccount" -> 17
                   [] fault = "WrongAccount" -> IF Round = 1 THEN 18 ELSE 0
                   [] OTHER -> IF Round = 1 THEN 0 ELSE 18,
     summary |-> CASE fault = "NoLoginSummary" -> "Missing"
                   [] fault = "LoginFailure" -> "Failure"
                   [] OTHER -> "Complete",
     \* The kernel and the login collector are independent. A complete
     \* summary can miss a storage error or the final desktop session.
     volumeError |-> fault = "RawVolumeError",
     desktopStart |-> IF fault = "LateDesktop" THEN 51 ELSE 48,
     queryStart |-> Seconds - 50,
     loginPid |-> 10, authPid |-> IF fault = "OtherSession" THEN 11 ELSE 10,
     authSecond |-> IF fault = "LateAuth" THEN 48 ELSE 47,
     storeMode |-> IF fault = "RamSample" THEN 0 ELSE NativeMode,
     flow |-> CASE fault = "NoDesktop" -> "LoginWindow"
                [] fault = "WrongFlow" -> IF Round = 1 THEN "Direct" ELSE "Setup"
                [] OTHER -> IF Round = 1 THEN "Setup" ELSE "Direct",
     \* Abstract the observer's tagged confirmation of setup and manual password login.
     observedUser |-> CASE fault = "Unobserved" -> "Missing"
                        [] fault = "OtherUser" -> "Other"
                        [] OTHER -> "NewUser"]
UfsEvidence == target = "UFS" /\ stats.commits > 0 /\ stats.fail = 0
SessionEvidence(c) ==
    /\ ~c.volumeError /\ c.desktopStart <= c.queryStart
    /\ c.authPid = c.loginPid /\ c.authSecond + 1 <= c.desktopStart
SigninEvidence ==
    /\ UfsEvidence /\ StoreAfter = StoreSeed /\ GenerationAfter = Generation
    /\ SessionEvidence(Capture)
    /\ before # "Missing" /\ After # "Missing" /\ before # After
    /\ Capture.bootIn # Capture.bootOut
    /\ Capture.account = (IF Round = 1 THEN 0 ELSE 18)
    /\ Capture.flow = (IF Round = 1 THEN "Setup" ELSE "Direct")
    /\ Capture.summary = "Complete" /\ Capture.storeMode = 2 /\ Capture.observedUser # "Missing"
Continuous(a, b) ==
    /\ a.identity = b.identity /\ a.finish = b.start /\ b.finish # a.start
    /\ a.bootOut = b.bootIn /\ b.bootOut # a.bootIn /\ a.order = b.order
    /\ a.tag # b.tag /\ a.logId # b.logId /\ a.observedUser = b.observedUser
RunPassed ==
    /\ fault # "StaleLog"
    /\ CASE trial -> RamEvidence [] signin -> SigninEvidence [] OTHER -> UfsEvidence

Verify ==
    /\ phase = "Verify" /\ UNCHANGED media
    /\ IF signin /\ Round = 1 /\ RunPassed
       THEN /\ history' = <<Capture>> /\ phase' = "Inspect"
            /\ flag' = "Previous" /\ manifest' = "Previous"
            /\ target' = "None" /\ before' = "Missing" /\ stats' = EmptyStats
            /\ UNCHANGED <<accepted, bootSeed>>
       ELSE /\ phase' = "Done"
            /\ accepted' = (RunPassed /\ (signin => Round = 2 /\ Continuous(history[1], Capture)))
            /\ UNCHANGED <<history, flag, manifest, target, before, stats, bootSeed>>

Next ==
    /\ UNCHANGED request
    /\ \/ Verify
       \/ /\ UNCHANGED history
          /\ (Inspect \/ Commit \/ Select
              \/ (UNCHANGED <<flag, manifest>> /\ (Open \/ Write \/ Reboot)))
       \/ (phase = "Done" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars /\ WF_vars(phase # "Done" /\ Next)

TypeOK ==
    /\ session \in Sessions /\ source \in Sources /\ ram \in BOOLEAN /\ persist \in 0..2
    /\ trace \in TraceModes /\ components \in SUBSET ProbeFiles /\ hashes \in HashCounts
    /\ span \in {6144, 12256} /\ defect \in Cases /\ injectAt \in InjectionRounds /\ Round \in 1..2
    /\ phase \in {"Inspect", "Commit", "Select", "Open", "Run", "Verify", "Done"}
    /\ flag \in {"Previous", "Current"} /\ manifest \in {"Previous", "Missing", "Current"}
    /\ bootSeed \in {"Empty", "SeedA", "SeedB"}
    /\ target \in {"None", "RAM", "UFS"} /\ accepted \in BOOLEAN
    /\ media \in [DOMAIN Initial -> {"SeedA", "SeedB", "OverlayA", "Empty", "Partial", "Written", "WrittenAgain"}]
    /\ before \in {"Missing", "OverlayA", "Written", "Different"} /\ stats.resident \in 0..ResidentLimit
    /\ stats.wr \in 0..2 /\ stats.fail \in 0..stats.wr /\ stats.commits \in 0..stats.wr

Exclusive ==
    /\ (fault \in SpanCases => target = "None")
    /\ (target = "RAM" => stats.resident + 4096 * 256 <= span * 256)
    /\ (phase = "Open" =>
          IF trial THEN ram /\ persist = 0 /\ before = Initial.UFS
          ELSE ~ram /\ persist = 2 /\ source = "Original")
    /\ (target = "RAM" => trial /\ ram /\ persist = 0 /\ NativeMode = 0 /\ LogicalPages = 2621440)
    /\ (target = "UFS" => ~trial /\ ~ram /\ persist = 2 /\ NativeMode = 2 /\ source = "Original")
    /\ (phase \in {"Run", "Verify"} => target # "None")
    /\ (fault \in {"StoreRefused", "MissingMode", "ModeChanged", "SwapOnRam", "NoPageTable"} => target = "None")

RuntimeExpected ==
    /\ (trial \/ (session = "persistent" /\ trace = "None") \/ (signin /\ trace = "Auth"))
    /\ (source # "FirstInstall" \/ (trial /\ AccountFiles \subseteq components))
    /\ components = Profiles[trace].files /\ hashes = Profiles[trace].hashes
RuntimeIsolation ==
    /\ (phase = "Inspect" => RuntimeMatches = RuntimeExpected)
    /\ (target = "UFS" /\ ~signin => components = {} /\ trace = "None" /\ hashes = NoHashes)
    /\ (phase = "Open" \/ target # "None" =>
          RuntimeExpected /\ (trial /\ LoginTrace => LoginSelector = 1))

SigninSafety ==
    /\ (signin /\ manifest = "Current" =>
          /\ span = 12256 /\ ~ram /\ persist = 2 /\ source = "Original" /\ ~Lab
          /\ trace = "Auth" /\ LoginSelector = 2
          /\ components = AccountFiles \cup LoginLogFiles
          /\ hashes = [bootlog |-> 0, account |-> 1, loginlog |-> 1, other |-> FALSE]
          /\ Seconds \in 100..1440 /\ fault \notin SigninArgsFaults \cup {"Reset", "InitEmpty"})
    /\ (signin /\ (phase = "Open" \/ target # "None") =>
          /\ fault \notin HeaderFaults /\ StoreSeed = Initial.Original /\ before # "Missing"
          /\ target \in {"None", "UFS"} /\ stats.resident = 0)
    /\ (signin /\ fault \in {"Reset", "InitEmpty", "InitProfile", "Restaged", "WrongStore"}
                             \cup HeaderFaults => target = "None" /\ stats.wr = 0)

SigninContinuity ==
    /\ (Round = 2 =>
          /\ signin /\ history[1].start = Initial.UFS /\ history[1].finish = "Written"
          /\ history[1].identity = [seed |-> "SeedA", uuid |-> "Kernel", generation |-> 1]
          /\ history[1].account = 0 /\ history[1].flow = "Setup" /\ history[1].observedUser = "NewUser"
          /\ history[1].storeMode = 2 /\ history[1].summary = "Complete"
          /\ SessionEvidence(history[1])
          /\ (stats.wr = 0 => media.UFS = history[1].finish))
    /\ (signin /\ accepted =>
          /\ Round = 2 /\ before = history[1].finish /\ After = media.UFS /\ After = "WrittenAgain"
          /\ Capture.identity = history[1].identity /\ Capture.account = 18 /\ Capture.flow = "Direct"
          /\ Capture.storeMode = 2 /\ Capture.summary = "Complete"
          /\ SessionEvidence(Capture)
          /\ Capture.observedUser = history[1].observedUser
          /\ <<history[1].bootIn, history[1].bootOut, Capture.bootIn, Capture.bootOut>> = <<1, 2, 2, 3>>
          /\ history[1].tag # Capture.tag /\ history[1].logId # Capture.logId)
    \* Pair faults must survive both local verifications and fail at the join.
    /\ (phase = "Done" /\ defect \in PairFaults =>
          Round = 2 /\ RunPassed /\ ~Continuous(history[1], Capture) /\ ~accepted)
    /\ (phase = "Done" /\ defect \in SigninRunFaults =>
          Round = injectAt /\ UfsEvidence /\ ~SigninEvidence /\ ~accepted)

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
          /\ (source # "Original" => trial /\ RamFileHash # "Original" /\ RamIdentity # Initial.Original)
          /\ (source = "FirstInstall" => ~Lab /\ LoginTrace)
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
    /\ media.FirstInstall = Initial.FirstInstall
    /\ (trial \/ ram \/ source # "Original" => media.UFS = Initial.UFS /\ stats.commits = 0)
    /\ (phase = "Run" /\ target = "RAM" /\ stats.wr = 0 => media.RAM = bootSeed)
    /\ (phase # "Run" \/ target # "RAM" => media.RAM = "Empty")

WriteEvidence ==
    /\ (phase = "Run" /\ stats.wr > 0 /\ stats.fail = 0 => media[target] = Written)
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
          (RuntimeExpected /\ defect = "OK" /\
           ((trial /\ ram /\ persist = 0) \/
            (~ram /\ persist = 2 /\ source = "Original" /\
             ((session = "persistent" /\ span = 6144) \/ (signin /\ span = 12256))))))

Resolves == <>(phase = "Done")
=============================================================================
