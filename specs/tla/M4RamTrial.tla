---------------------------- MODULE M4RamTrial ----------------------------
EXTENDS Naturals

\* One dual-boot M4 resume request. M3bDataBoot covers QFD2 restoration,
\* the persistent header protocol and launchd. Model sizes in 4 KiB pages.
Pages == 10 * 1024 * 256
Sources == {"Original", "Configured"}
Initial == [Original |-> "SeedA", Configured |-> "SeedB", UFS |-> "OverlayA", RAM |-> "Empty"]
EmptyStats == [resident |-> 0, wr |-> 0, fail |-> 0, commits |-> 0]
CommonFaults == {"WrongSize", "WrongUUID", "WrongStore", "DuplicateArg", "Reset", "InitEmpty",
                 "NoWrite", "ZeroCopy", "ShortWrite", "ShortThenFull", "StaleLog"}
RamFaults == {"NoDisplay", "NoDelta", "TooBrief", "ShortBefore", "ShortAfter", "DigestMismatch",
              "MissingMode", "ModeChanged", "SwapOnRam", "NoPageTable", "PageLimit", "MissingRow",
              "NoResident", "StoreActivity", "MissingCounter", "GrowFailure", "DecodeFailure"}
Cases(trial) == {"OK"} \cup CommonFaults \cup (IF trial THEN RamFaults ELSE {"StoreRefused", "NoCommit"})

\* The manifest, selected volume, q8b-ram switch and data-persist value
\* vary independently. FALSE for ram means the switch is absent.
VARIABLES trial, source, ram, persist, fault, span, phase, target, media, before, stats, accepted
\* The package writer checks one immutable snapshot of both sidecars.
VARIABLES trace, components, extraHash
TraceModes == {"None", "Activation", "Login"}
LogFiles == {"LogProgram", "LogJob"}
AccountFiles == {"AccountProgram", "AccountJob"}
ProbeFiles == LogFiles \cup AccountFiles
RuntimeMatches ==
    /\ (trace # "None" => trial)
    /\ components = CASE trace = "Activation" -> LogFiles
                      [] trace = "Login" -> AccountFiles
                      [] OTHER -> {}
    /\ extraHash = trace
request == <<trial, source, ram, persist, fault, span, trace, components, extraHash>>
vars == <<request, phase, target, media, before, stats, accepted>>
ResidentLimit == (IF span >= 11 * 1024 THEN 3 ELSE 2) * 1024 * 256
SpanCases == IF span = 12256 THEN {"SmallBoard", "LostExclusion", "OversizedCompressor"} ELSE {}

Init ==
    /\ trial \in BOOLEAN /\ source \in Sources /\ ram \in BOOLEAN /\ persist \in 0..2
    /\ trace \in TraceModes /\ components \in SUBSET ProbeFiles /\ extraHash \in TraceModes
    /\ span \in (IF trial THEN {6144, 12256} ELSE {6144})
    /\ fault \in (Cases(trial) \cup SpanCases)
    /\ phase = "Inspect" /\ target = "None" /\ media = Initial
    /\ before = "Missing" /\ stats = EmptyStats /\ accepted = FALSE

LogicalPages == IF fault = "WrongSize" THEN Pages - 1 ELSE Pages
StoreSeed == IF fault = "WrongStore" THEN "SeedB" ELSE "SeedA"
ModeOK == IF trial THEN ram /\ persist = 0 ELSE ~ram /\ persist = 2 /\ source = "Original"
CanPublish ==
    /\ ModeOK /\ RuntimeMatches /\ LogicalPages = Pages /\ fault # "WrongUUID"
    \* The persistent header always identifies the original seed, even if
    \* the kernel and packed RAM volume use a different matched UUID.
    /\ StoreSeed = media.Original
    /\ fault \notin ({"DuplicateArg", "Reset", "InitEmpty"} \cup SpanCases)
    /\ (trial => fault \notin {"NoDisplay", "NoDelta", "TooBrief", "SwapOnRam"})

Inspect ==
    /\ phase = "Inspect"
    /\ before' = IF trial /\ fault # "ShortBefore" THEN media.UFS ELSE "Missing"
    /\ phase' = IF CanPublish /\ (~trial \/ before' # "Missing") THEN "Open" ELSE "Done"
    /\ UNCHANGED <<target, media, stats, accepted>>

\* Check the effective native store mode independently of the manifest.
\* A refused persistent open cannot select the writable RAM disk.
NativeMode == IF fault = "ModeChanged" THEN 2 ELSE persist
Open ==
    /\ phase = "Open"
    /\ target' = CASE ram /\ LogicalPages = Pages /\ NativeMode = 0
                          /\ fault \notin {"MissingMode", "NoPageTable", "SwapOnRam"} -> "RAM"
                   [] ~ram /\ NativeMode = 2 /\ fault # "StoreRefused" -> "UFS"
                   [] OTHER -> "None"
    /\ phase' = IF target' = "None" THEN "Done" ELSE "Run"
    /\ IF target' = "RAM"
       THEN /\ media' = [media EXCEPT !.RAM = media[source]]
            /\ stats' = [stats EXCEPT !.resident = IF fault = "PageLimit" THEN ResidentLimit - 1 ELSE 1]
       ELSE UNCHANGED <<media, stats>>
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
    /\ UNCHANGED <<phase, target, before, accepted>>

\* Retain the final BootLog sample and the selected backend as witnesses.
Reboot ==
    /\ phase = "Run" /\ stats.wr = WriteCount /\ phase' = "Verify"
    /\ media' = [media EXCEPT !.RAM = "Empty"]
    /\ UNCHANGED <<target, before, stats, accepted>>

After == CASE fault = "ShortAfter" -> "Missing"
           [] fault = "DigestMismatch" -> "Different"
           [] OTHER -> media.UFS
NativeIdle == target = "RAM" /\ stats.commits = 0 /\ fault \notin {"StoreActivity", "MissingCounter"}
RamEvidence ==
    /\ NativeIdle /\ before # "Missing" /\ After = before
    /\ fault # "MissingRow" /\ (IF fault = "NoResident" THEN 0 ELSE stats.resident) > 0
    /\ stats.wr > 0 /\ stats.fail = 0
Verify ==
    /\ phase = "Verify" /\ phase' = "Done"
    /\ accepted' = (fault # "StaleLog" /\
          IF trial THEN RamEvidence ELSE target = "UFS" /\ stats.commits > 0 /\ stats.fail = 0)
    /\ UNCHANGED <<target, media, before, stats>>

Next ==
    /\ UNCHANGED request
    /\ (Inspect \/ Open \/ Write \/ Reboot \/ Verify \/ (phase = "Done" /\ UNCHANGED vars))
Spec == Init /\ [][Next]_vars /\ WF_vars(phase # "Done" /\ Next)

TypeOK ==
    /\ trial \in BOOLEAN /\ source \in Sources /\ ram \in BOOLEAN /\ persist \in 0..2
    /\ trace \in TraceModes /\ components \in SUBSET ProbeFiles /\ extraHash \in TraceModes
    /\ span \in {6144, 12256} /\ fault \in (Cases(trial) \cup SpanCases)
    /\ phase \in {"Inspect", "Open", "Run", "Verify", "Done"}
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

RuntimeIsolation ==
    /\ (target = "UFS" => components = {} /\ trace = "None" /\ extraHash = "None")
    /\ (phase = "Open" \/ target # "None" =>
          \/ (trace = "None" /\ extraHash = "None" /\ components = {})
          \/ (trial /\ ram /\ persist = 0 /\
              ((trace = "Activation" /\ extraHash = "Activation" /\ components = LogFiles) \/
               (trace = "Login" /\ extraHash = "Login" /\ components = AccountFiles))))

Isolation ==
    /\ media.Original = Initial.Original /\ media.Configured = Initial.Configured
    /\ (trial \/ ram \/ source = "Configured" => media.UFS = Initial.UFS /\ stats.commits = 0)
    /\ (phase = "Run" /\ target = "RAM" /\ stats.wr = 0 => media.RAM = Initial[source])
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
          (RuntimeMatches /\ fault = "OK" /\ ((trial /\ ram /\ persist = 0) \/
                           (~trial /\ ~ram /\ persist = 2 /\ source = "Original"))))

Resolves == <>(phase = "Done")
=============================================================================
