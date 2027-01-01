------------------------- MODULE UfsPartitionSafety -------------------------
EXTENDS Naturals

\* Archived packages use their own geometry. Native runtime discovery
\* additionally exercises a shorter LUN and an unaligned physical tail.
\* Inclusive 4096-byte LBAs. Both 1 MiB margins are outside usable
\* space. The primary occupies 0..5, the early logger uses 16..255.
CONSTANT PackagePages
VARIABLE TotalBlocks
Margin          == 256
EarlyLogStart   == 16
EarlyLogEnd     == 255
ShngRootBlocks  == 4297728
MinGuardBlocks  == 1024
BootLogBlocks   == 8192
BackupGptStart  == TotalBlocks - 5
UserdataEnd     == (TotalBlocks \div Margin - 1) * Margin - 1
BootLogStart    == UserdataEnd + 1 - BootLogBlocks
LegacyExport    == 65536
ExportBlocks(l) == IF l = "NativeAPFS" THEN 0 ELSE LegacyExport

\* GPT slots 1..4. The byte-level check binds each slot to both GUIDs.
Slot(label, first, last) == [name |-> label, first |-> first, last |-> last, attrs |-> 0]
Slots == <<Slot("efi", 256, 131327),
        Slot("macos-system", 131328, 4430079),
        Slot("macos-data", 4430080, BootLogStart - 1),
        Slot("q8b-log", BootLogStart, UserdataEnd)>>
DataPages == TotalBlocks - (TotalBlocks % Margin) - Margin - BootLogBlocks - Slots[3].first
DataBlocks == Slots[3].last - Slots[3].first + 1

PartitionSafety ==
  /\ 5 < EarlyLogStart /\ EarlyLogStart + 239 = EarlyLogEnd
  /\ EarlyLogEnd + 1 = Margin /\ Slots[1].first = Margin
  /\ Slots[1].first + 131072 = Slots[2].first
  /\ Slots[2].first + ShngRootBlocks + MinGuardBlocks = Slots[3].first
  /\ Slots[4].first = BootLogStart /\ Slots[4].last = UserdataEnd
  /\ Slots[4].last + Margin + 1 = TotalBlocks - (TotalBlocks % Margin)
  /\ UserdataEnd < BackupGptStart /\ BackupGptStart + 5 = TotalBlocks
  /\ \A i \in 1..4 :
       /\ Slots[i].attrs = 0 /\ Slots[i].first <= Slots[i].last
       /\ Slots[i].first % Margin = 0
       /\ \A j \in (i+1)..4 : Slots[i].last < Slots[j].first
  /\ \A i \in 1..3 : Slots[i].last + 1 = Slots[i+1].first

MaximalData ==
  /\ Slots[3].first = 4430080 /\ DataBlocks = DataPages
  /\ Slots[3].first + DataPages = BootLogStart
  /\ DataPages > 0 /\ DataPages % Margin = 0

Legacy == {"StandaloneEDL", "DualBootDev"}
Layouts == Legacy \cup {"NativeAPFS"}
LegacyStart(l) == IF l = "DualBootDev" THEN 23658752 ELSE 131328
LegacySafety ==
  /\ Margin + 65536 = 65792 /\ 65792 + 23592960 = LegacyStart("DualBootDev")
  /\ Margin + 131072 = LegacyStart("StandaloneEDL")
  /\ \A l \in Legacy :
       LegacyStart(l) + ShngRootBlocks + MinGuardBlocks <= PackagePages - Margin - BootLogBlocks - ExportBlocks(l)

\* Use exercises the existing host, raw Fastboot and runtime paths.
\* The installer never provisions a user. The blank APFS image is separate
\* from the ESP. An update takes its identity from the installed container.
Operations == {"Install", "Update", "Use"}
MixedTables == {"OldPrimary", "OldBackup", "Hybrid", "OldDataType"}
BadPair == MixedTables \cup {"LegacyPair"}
BadTarget == {"WrongLun", "WrongBlockSize", "SpiNor", "BadCapacity", "BadMedia"}
BadContainer == {"Zero", "OldOverlay", "BadChecksum", "WrongSize", "ZeroTransaction"}
BadSparse == {"MissingImage", "BadSparseHeader", "WrongChunkType", "NoFirstRaw",
              "ShortImage", "PastEnd", "BadNXSB"}
GptCuts == {"TornBackup", "AfterBackup", "ReinstallCut", "TornPrimary", "AfterPrimary"}
Retries == {"RetryData", "RetryBackup", "RetryESP"}
Cases(op) ==
  CASE op = "Use" -> {"OK"} \cup MixedTables
    [] op = "Update" -> BadTarget \cup BadPair \cup BadContainer \cup
         {"OK", "DifferentContainer", "SystemMismatch", "ChangedStore", "ChangedGPT", "RetryESP"}
    [] OTHER -> BadTarget \cup BadSparse \cup GptCuts \cup
         {"OK", "MissingMedia", "SameSystem", "Readback", "ChangedGPT", "Reinstall", "BlankDisk",
          "InvalidateReadback", "DataReadback", "NXReadback", "ChangedStore", "RetryData", "RetryBackup"}

VARIABLES layout, operation, fault, phase, writtenRegions, backupsPresent,
          loopSectorSize, earlyLba, runtimeRegion, tx
fixed == <<layout, operation, fault, TotalBlocks>>
host == <<backupsPresent, loopSectorSize, earlyLba, runtimeRegion>>
vars == <<fixed, phase, writtenRegions, host, tx>>
Dual == layout = "DualBootDev"
Updating == operation = "Update"
Pair(l) == <<l, l>>
NewPair == Pair("NativeAPFS")
InitialPair ==
  CASE fault = "OldPrimary" -> <<"StandaloneEDL", "NativeAPFS">>
    [] fault = "OldBackup" -> <<"NativeAPFS", "StandaloneEDL">>
    [] fault = "Hybrid" -> Pair("Hybrid")
    [] fault = "OldDataType" -> Pair("OldDataType")
    [] operation = "Use" -> Pair(layout)
    [] fault = "LegacyPair" -> Pair("StandaloneEDL")
    [] Updating \/ fault \in {"Reinstall", "ReinstallCut"} -> NewPair
    [] fault = "BlankDisk" -> Pair("Empty")
    [] OTHER -> Pair("StandaloneEDL")
Recognized(pair) == pair[1] = pair[2] /\ pair[1] \in Layouts
Regions == {"SpiNorXblUefi", "GPT", "BackupGPT", "ESP", "UbuntuRootfs", "ShngRoot",
            "GuardGap", "EarlyLog", "BootLog", "Data"}
Terminals == {"Done", "Rejected", "Recognized"}
Device == [memory |-> IF fault = "SpiNor" THEN "SPI" ELSE "UFS",
           lun |-> IF fault = "WrongLun" THEN 1 ELSE 0,
           sector |-> IF fault = "WrongBlockSize" THEN 512 ELSE 4096,
           blocks |-> IF fault = "BadCapacity" THEN TotalBlocks - 1 ELSE TotalBlocks]
OnTarget == Device.memory = "UFS" /\ Device.lun = 0 /\ Device.sector = 4096 /\ Device.blocks = TotalBlocks
ValidNX == {"InstalledA", "InstalledB", "Fresh"}
Original == CASE fault \in BadContainer -> fault
              [] fault = "DifferentContainer" -> "InstalledB"
              [] Updating -> "InstalledA"
              [] OTHER -> "Unprepared"
\* Compare the live first block again after programming. A valid but different
\* container at the same address is a failure, even if both GPTs still match.
ObservedNX == IF fault = "ChangedStore" THEN "InstalledB" ELSE tx.nx
ObservedGPT == IF fault = "ChangedGPT" THEN Pair("Invalid") ELSE tx.gpt
Init ==
  /\ layout \in Layouts
  /\ operation \in IF layout = "NativeAPFS" THEN Operations ELSE {"Use"}
  /\ TotalBlocks \in IF layout = "NativeAPFS" /\ operation = "Use"
                     THEN {PackagePages, 4430080 + BootLogBlocks + 2 * Margin, PackagePages + Margin + 13}
                     ELSE {PackagePages}
  /\ fault \in Cases(operation)
  /\ phase = IF operation = "Use" THEN "Probe" ELSE "Preflight"
  /\ writtenRegions = {} /\ backupsPresent = FALSE /\ loopSectorSize = 0
  /\ earlyLba = 0 /\ runtimeRegion = "None"
  /\ tx = [gpt |-> InitialPair, nx |-> Original, saved |-> "None", retried |-> FALSE,
           verified |-> 0, skipped |-> 0, cursor |-> 0, raw |-> {}, matching |-> {}, copied |-> {}]

\* Both cold discovery and a power cut between GPT writes go through
\* the same check. Recognition alone cannot report an install success.
Probe ==
  /\ phase = "Probe" /\ UNCHANGED <<host, tx, writtenRegions>>
  /\ phase' = CASE ~Recognized(tx.gpt) -> "Rejected"
                [] operation = "Use" -> "Host"
                [] OTHER -> "Recognized"

\* Only the developer route requires host backups and a 512-byte loop.
HostTargets ==
  CASE loopSectorSize # 0 -> {{"ESP"}}
    [] layout = "StandaloneEDL" -> {{"ESP"}, {"ShngRoot"}, {"GPT", "ESP", "ShngRoot", "BackupGPT"}}
    [] OTHER -> {{"ESP"}, {"ShngRoot"}}

HostStep ==
  /\ phase = "Host" /\ UNCHANGED <<earlyLba, runtimeRegion>>
  /\ \/ /\ Dual /\ ~backupsPresent /\ backupsPresent' = TRUE
        /\ UNCHANGED <<phase, loopSectorSize, writtenRegions>>
     \/ /\ (~Dual \/ backupsPresent) /\ UNCHANGED backupsPresent
        /\ \/ /\ Dual /\ loopSectorSize' = IF loopSectorSize = 0 THEN 512 ELSE 0
              /\ UNCHANGED <<phase, writtenRegions>>
           \/ /\ UNCHANGED loopSectorSize
              /\ \/ /\ loopSectorSize = 0 /\ phase' = "Runtime" /\ UNCHANGED writtenRegions
                 \/ /\ UNCHANGED phase
                    /\ \E targets \in HostTargets : writtenRegions' = writtenRegions \cup targets

RuntimeStep ==
  /\ phase = "Runtime" /\ UNCHANGED <<backupsPresent, loopSectorSize, writtenRegions>>
  /\ \/ /\ phase' = "Host" /\ UNCHANGED <<runtimeRegion, earlyLba>>
     \/ /\ UNCHANGED phase
        /\ runtimeRegion' \in {"EarlyLog", "BootLog", IF layout \in Legacy THEN "DataStore" ELSE "APFS"} \cup
                               (IF ExportBlocks(layout) > 0 THEN {"Export"} ELSE {})
        /\ earlyLba' \in IF runtimeRegion' = "EarlyLog" THEN {EarlyLogStart, 21, EarlyLogEnd}
                         ELSE {earlyLba}

Preflight ==
  /\ phase = "Preflight" /\ UNCHANGED writtenRegions
  /\ phase' = CASE ~OnTarget \/ fault = "BadMedia" -> "Rejected"
                [] Updating /\ (tx.gpt # NewPair \/ tx.nx \notin ValidNX) -> "Rejected"
                [] ~Updating /\ fault \in BadSparse -> "Rejected"
                [] OTHER -> "System"
  /\ tx' = IF Updating /\ phase' = "System" THEN [tx EXCEPT !.saved = tx.nx] ELSE tx

\* Compare each 1 GiB segment and the short tail before extracting it.
\* For a full kit each segment can independently match. Merge histories
\* by verified prefix and total skipped blocks. A failed readback stops.
ChunkBlocks == 262144
PieceSize == IF tx.verified + ChunkBlocks <= ShngRootBlocks THEN ChunkBlocks
             ELSE ShngRootBlocks - tx.verified
Comparisons == CASE tx.retried -> {TRUE}
                 [] Updating -> {fault # "SystemMismatch" \/ PieceSize = ChunkBlocks}
                 [] fault = "OK" -> BOOLEAN
                 [] fault = "SameSystem" -> {TRUE}
                 [] fault = "BlankDisk" -> {FALSE}
                 [] OTHER -> {tx.verified = 0}
SystemPiece ==
  /\ phase = "System" /\ tx.verified < ShngRootBlocks
  /\ \E matches \in Comparisons :
       LET write == ~matches /\ ~Updating /\ fault # "MissingMedia"
           failed == ~matches /\ (~write \/ fault = "Readback")
           limit == tx.verified + PieceSize
       IN /\ writtenRegions' = IF write THEN writtenRegions \cup {"ShngRoot"} ELSE writtenRegions
          /\ tx' = [tx EXCEPT !.verified = IF failed THEN @ ELSE limit,
                               !.skipped = IF matches THEN @ + PieceSize ELSE @]
          /\ phase' = CASE failed -> "Rejected"
                        [] limit < ShngRootBlocks -> "System"
                        [] Updating -> "ESP"
                        [] OTHER -> "ClearLogs"

\* macos-data.simg has RAW at [0,2) and the last page, with DONT_CARE
\* between them. Block zero is invalidated first and published last.
LastPage == DataPages - 1
Body == {1, LastPage}
DataPhases == {"Invalidate", "ReadBlank", "Sparse", "ReadRaw", "CommitNX", "ReadNX"}
DataFailures == {"InvalidateReadback", "DataReadback", "NXReadback"}
InstallData ==
  \/ /\ phase = "ClearLogs" /\ phase' = "Invalidate" /\ UNCHANGED tx
     /\ writtenRegions' = writtenRegions \cup {"EarlyLog", "BootLog"}
  \/ /\ phase = "Invalidate" /\ phase' = "ReadBlank"
     /\ writtenRegions' = writtenRegions \cup {"Data"}
     /\ tx' = [tx EXCEPT !.nx = "Zero"]
  \/ /\ phase = "ReadBlank" /\ UNCHANGED writtenRegions
     /\ phase' = IF fault = "InvalidateReadback" THEN "Rejected" ELSE "Sparse"
     /\ tx' = [tx EXCEPT !.cursor = 1]
  \/ /\ phase = "Sparse" /\ tx.cursor = 2
     /\ UNCHANGED <<phase, writtenRegions>>
     /\ tx' = [tx EXCEPT !.cursor = LastPage]
  \/ /\ phase = "Sparse" /\ tx.cursor \in Body /\ UNCHANGED writtenRegions
     /\ phase' = "ReadRaw"
     \* On retry compare every RAW extent again, including matching bytes.
     /\ tx' = IF tx.cursor \in tx.matching THEN tx
              ELSE [tx EXCEPT !.copied = @ \cup {tx.cursor}, !.matching = @ \cup {tx.cursor}]
  \/ /\ phase = "ReadRaw" /\ UNCHANGED writtenRegions
     /\ phase' = CASE tx.cursor = 1 -> "Sparse"
                   [] fault = "DataReadback" -> "Rejected"
                   [] fault = "RetryData" /\ ~tx.retried -> "Stopped"
                   [] OTHER -> "CommitNX"
     /\ tx' = IF phase' \in {"Stopped", "Rejected"} THEN [tx EXCEPT !.matching = @ \ {tx.cursor}]
              ELSE [tx EXCEPT !.raw = @ \cup {tx.cursor}, !.cursor = @ + 1]
  \/ /\ phase = "CommitNX" /\ phase' = "ReadNX" /\ UNCHANGED writtenRegions
     /\ tx' = [tx EXCEPT !.nx = IF fault = "NXReadback" THEN "Invalid" ELSE "Fresh"]
  \/ /\ phase = "ReadNX" /\ UNCHANGED <<tx, writtenRegions>>
     /\ phase' = IF tx.nx = "Fresh" THEN "ESP" ELSE "Rejected"

Publish ==
  \/ /\ phase = "ESP" /\ writtenRegions' = writtenRegions \cup {"ESP"} /\ UNCHANGED tx
     /\ phase' = CASE ~Updating -> "BackupGPT"
                   [] fault = "RetryESP" /\ ~tx.retried -> "Stopped"
                   [] OTHER -> "Verify"
  \/ /\ phase = "BackupGPT" /\ writtenRegions' = writtenRegions \cup {"BackupGPT"}
     /\ tx' = [tx EXCEPT !.gpt[2] = IF fault = "TornBackup" THEN "Invalid" ELSE "NativeAPFS"]
     /\ phase' = CASE fault = "RetryBackup" /\ ~tx.retried -> "Stopped"
                   [] fault \in {"TornBackup", "AfterBackup", "ReinstallCut"} -> "Probe"
                   [] OTHER -> "PrimaryGPT"
  \/ /\ phase = "PrimaryGPT" /\ writtenRegions' = writtenRegions \cup {"GPT"}
     /\ tx' = [tx EXCEPT !.gpt[1] = IF fault = "TornPrimary" THEN "Invalid" ELSE "NativeAPFS"]
     /\ phase' = IF fault \in {"TornPrimary", "AfterPrimary"} THEN "Probe" ELSE "Verify"
  \/ /\ phase = "Verify" /\ UNCHANGED <<tx, writtenRegions>>
     /\ phase' = IF ObservedGPT = NewPair /\ ObservedNX = (IF Updating THEN tx.saved ELSE "Fresh")
                 THEN "Done" ELSE "Rejected"

\* A new, explicit invocation after a single interruption. Disk contents
\* survive. All per-invocation checks, including system comparison, restart.
Retry ==
  /\ phase = "Stopped" /\ phase' = "Preflight" /\ writtenRegions' = {}
  /\ tx' = [tx EXCEPT !.retried = TRUE, !.saved = "None", !.verified = 0,
                       !.skipped = 0, !.cursor = 0, !.raw = {}, !.copied = {}]

Next ==
  /\ UNCHANGED fixed
  /\ \/ Probe
     \/ /\ operation = "Use" /\ UNCHANGED tx /\ (HostStep \/ RuntimeStep)
     \/ /\ operation # "Use" /\ UNCHANGED host
        /\ (Preflight \/ SystemPiece \/ InstallData \/ Publish \/ Retry)
     \/ /\ phase \in Terminals /\ UNCHANGED <<phase, writtenRegions, host, tx>>

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
  /\ layout \in Layouts /\ operation \in Operations /\ fault \in Cases(operation)
  /\ phase \in Terminals \cup {"Host", "Runtime", "Preflight", "System", "ClearLogs", "Stopped",
                             "ESP", "BackupGPT", "PrimaryGPT", "Probe", "Verify"} \cup DataPhases
  /\ writtenRegions \subseteq Regions /\ backupsPresent \in BOOLEAN /\ loopSectorSize \in {0, 512}
  /\ runtimeRegion \in {"None", "EarlyLog", "BootLog", "DataStore", "APFS", "Export"}
  /\ tx.gpt \in [1..2 -> Layouts \cup {"Hybrid", "OldDataType", "Invalid", "Empty"}]
  /\ tx.nx \in ValidNX \cup BadContainer \cup {"Unprepared", "Invalid"}
  /\ tx.saved \in ValidNX \cup {"None"} /\ tx.retried \in BOOLEAN
  /\ tx.cursor \in {0, 1, 2, LastPage, DataPages} /\ tx.raw \subseteq tx.matching /\ tx.matching \subseteq Body
  /\ tx.copied \subseteq Body
  /\ 0 <= tx.skipped /\ tx.skipped <= tx.verified /\ tx.verified <= ShngRootBlocks

SpiNorBootloaderImmutable ==
  /\ writtenRegions \cap {"SpiNorXblUefi", "GuardGap"} = {}
  /\ (writtenRegions # {} \/ runtimeRegion # "None" => OnTarget)
DualBootUbuntuImmutable == Dual => writtenRegions \cap {"UbuntuRootfs", "GPT", "BackupGPT"} = {}
EarlyLoggerBounded == earlyLba = 0 \/ (EarlyLogStart <= earlyLba /\ earlyLba <= EarlyLogEnd)
RootImageImmutableAtRuntime == runtimeRegion \notin {"ShngRoot", "GuardGap", "ESP", "GPT", "BackupGPT"}
EspMountSectorSize512 == loopSectorSize # 0 => Dual /\ loopSectorSize = 512
LoopDetachedOnPowerCycle == phase = "Runtime" => loopSectorSize = 0
BackupBeforeMutate ==
  /\ (Dual /\ (writtenRegions # {} \/ loopSectorSize # 0 \/ phase = "Runtime") => backupsPresent)
  /\ (operation # "Use" => ~backupsPresent)

LogIsolation ==
  /\ BootLogStart + BootLogBlocks = UserdataEnd + 1 /\ BootLogBlocks = 32 * Margin
  /\ (layout = "NativeAPFS" => ExportBlocks(layout) = 0 /\ runtimeRegion \notin {"Export", "DataStore"})
  /\ (runtimeRegion = "APFS" => layout = "NativeAPFS")
  /\ (runtimeRegion = "Export" => layout \in Legacy /\ ExportBlocks(layout) = 65536)

AccessCoverage ==
  /\ (phase \in {"Host", "Runtime"} => tx.gpt = Pair(layout))
  /\ (phase = "Host" /\ loopSectorSize = 0 /\ (~Dual \/ backupsPresent) =>
        ENABLED (Next /\ phase' = "Runtime"))
  /\ (phase = "Runtime" =>
        /\ ENABLED (Next /\ phase' = "Runtime" /\ runtimeRegion' = "BootLog")
        /\ ENABLED (Next /\ phase' = "Runtime" /\
                     runtimeRegion' = (IF layout \in Legacy THEN "DataStore" ELSE "APFS"))
        /\ (ENABLED (Next /\ phase' = "Runtime" /\ runtimeRegion' = "Export")) = (layout \in Legacy))
  /\ (phase = "System" /\ operation = "Install" /\ fault = "OK" =>
        /\ ENABLED (Next /\ tx'.skipped = tx.skipped + PieceSize)
        /\ ENABLED (Next /\ tx'.skipped = tx.skipped /\ "ShngRoot" \in writtenRegions'))

DeploymentSafety ==
  /\ (operation # "Use" /\ writtenRegions \ {"ShngRoot"} # {} => tx.verified = ShngRootBlocks)
  /\ (phase = "Done" => "ESP" \in writtenRegions /\ tx.gpt = NewPair /\
        (Updating \/ {"Data", "EarlyLog", "BootLog", "BackupGPT", "GPT"} \subseteq writtenRegions))
  /\ (phase = "Done" => ("ShngRoot" \in writtenRegions) = (tx.skipped < ShngRootBlocks))
  /\ (fault \in {"SameSystem", "MissingMedia"} => "ShngRoot" \notin writtenRegions)
  /\ (fault = "BlankDisk" => tx.skipped = 0)
  /\ (fault \in BadPair \cup BadTarget \cup BadContainer \cup BadSparse \cup {"SystemMismatch"} =>
        writtenRegions = {})
  /\ (phase = "Recognized" => tx.gpt = NewPair)

SparseSafety ==
  /\ (phase \in DataPhases => operation = "Install" /\ tx.verified = ShngRootBlocks)
  /\ (phase \in {"ReadBlank", "Sparse", "ReadRaw", "CommitNX"} => tx.nx = "Zero" /\ "Data" \in writtenRegions)
  /\ (phase = "ReadRaw" => tx.cursor \in Body /\ Slots[3].first + tx.cursor < BootLogStart)
  /\ (phase \in {"CommitNX", "ReadNX"} => tx.raw = Body /\ tx.cursor = DataBlocks)
  /\ (operation = "Install" /\ (phase = "ESP" \/ "ESP" \in writtenRegions) =>
        tx.raw = Body /\ tx.cursor = DataBlocks /\ tx.nx = "Fresh")
  /\ (fault \in DataFailures => writtenRegions \cap {"ESP", "BackupGPT", "GPT"} = {})
  /\ (fault = "RetryData" /\ phase = "Stopped" => tx.nx = "Zero" /\ tx.raw = {1} /\ tx.matching = {1})
  /\ (fault = "RetryData" /\ phase = "Done" => tx.copied = {LastPage})
  /\ (fault = "RetryBackup" /\ phase = "Done" => tx.copied = {})

UpdateIdentity ==
  /\ (Updating => writtenRegions \subseteq {"ESP"} /\ tx.nx = Original /\ tx.gpt = InitialPair /\
                  tx.verified = tx.skipped /\ tx.raw = {} /\ tx.cursor = 0)
  /\ (Updating /\ "ESP" \in writtenRegions => tx.saved = Original /\ tx.saved \in ValidNX)
  /\ (phase = "Done" => ObservedGPT = NewPair /\ ObservedNX = tx.nx)

PublicationOrder ==
  [][ /\ ("Data" \in writtenRegions' \ writtenRegions => phase = "Invalidate" /\ operation = "Install")
      /\ (tx'.nx # tx.nx => phase \in {"Invalidate", "CommitNX"})
      /\ (phase' = "Sparse" /\ phase # "Sparse" => phase \in {"ReadBlank", "ReadRaw"})
      /\ (tx'.copied \ tx.copied # {} => phase = "Sparse" /\ tx.cursor \in Body \ tx.matching /\
            tx'.copied \ tx.copied = {tx.cursor} /\ tx.nx = "Zero")
      /\ (phase = "Sparse" /\ tx.cursor = 2 => UNCHANGED <<writtenRegions, tx.raw, tx.matching, tx.nx, tx.copied>>)
      /\ (tx'.raw \ tx.raw # {} => phase = "ReadRaw" /\ tx'.raw \ tx.raw = {tx.cursor})
      /\ (phase' = "ESP" => phase = (IF Updating THEN "System" ELSE "ReadNX"))
      /\ (phase' = "BackupGPT" => phase = "ESP" /\ operation = "Install")
      /\ (phase' = "PrimaryGPT" => phase = "BackupGPT" /\ tx'.gpt[2] = "NativeAPFS")
      /\ (tx'.gpt[1] # tx.gpt[1] => phase = "PrimaryGPT" /\ "BackupGPT" \in writtenRegions)
      /\ (tx'.gpt[2] # tx.gpt[2] => phase = "BackupGPT")
      /\ (phase' = "Verify" => phase = (IF Updating THEN "ESP" ELSE "PrimaryGPT"))
      /\ (phase = "Stopped" => ~tx.retried /\ tx'.retried /\ phase' = "Preflight" /\
            UNCHANGED <<tx.gpt, tx.nx, tx.matching>> /\ tx'.verified = 0 /\ tx'.raw = {} /\ tx'.saved = "None")
    ]_vars

Expected ==
  CASE fault \in {"OK", "SameSystem", "BlankDisk", "Reinstall", "DifferentContainer"} \cup Retries -> "Done"
    [] fault \in {"AfterPrimary", "ReinstallCut"} -> "Recognized"
    [] OTHER -> "Rejected"
DeploymentResolves ==
  /\ (phase = "Preflight") ~> (phase = Expected)
  /\ (phase = "Probe" /\ operation = "Use") ~> (phase = (IF fault = "OK" THEN "Host" ELSE "Rejected"))
InterruptionCoverage ==
  /\ (phase = "Preflight" /\ fault \in GptCuts) ~> (phase = "Probe")
  /\ (phase = "Preflight" /\ fault = "AfterBackup") ~> (phase = "Probe" /\ tx.gpt[1] # tx.gpt[2])
  /\ (phase = "Preflight" /\ fault = "ReinstallCut") ~> (phase = "Probe" /\ tx.gpt = NewPair /\ "GPT" \notin writtenRegions)
  /\ (phase = "Preflight" /\ fault = "DataReadback") ~> (phase = "Rejected" /\ tx.raw = {1} /\ tx.nx = "Zero")
  /\ (phase = "Preflight" /\ fault \in Retries /\ ~tx.retried) ~> (phase = "Stopped")
  /\ (phase = "Stopped") ~> (phase = "Done" /\ tx.retried /\ tx.skipped = ShngRootBlocks)
  /\ (phase = "Preflight" /\ fault \in {"ChangedStore", "ChangedGPT"}) ~> (phase = "Verify")

=============================================================================
