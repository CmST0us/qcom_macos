------------------------- MODULE UfsPartitionSafety -------------------------
EXTENDS Naturals

\* Inclusive 4096-byte LUN 0 LBAs. Both 1 MiB margins are outside usable
\* space. The primary occupies 0..5, the early logger uses 16..255.
TotalBlocks     == 31246336
Margin          == 256
EarlyLogStart   == 16
EarlyLogEnd     == 255
ShngRootBlocks  == 4297728
MinGuardBlocks  == 1024
BootLogBlocks   == 8192
BackupGptStart  == TotalBlocks - 5
UserdataEnd     == TotalBlocks - Margin - 1
BootLogStart    == UserdataEnd + 1 - BootLogBlocks
LegacyExport    == 65536
ExportBlocks(l) == IF l = "StandaloneV2" THEN 0 ELSE LegacyExport

\* GPT slots 1..4. The byte-level check binds each slot to both GUIDs.
Slot(label, first, last) == [name |-> label, first |-> first, last |-> last, attrs |-> 0]
V2 == <<Slot("efi", 256, 131327),
        Slot("macos-system", 131328, 4430079),
        Slot("macos-data", 4430080, 31237887),
        Slot("q8b-log", 31237888, 31246079)>>
DataPages == 26806988  \* 109801422848 bytes. Keep TLC arithmetic in 4 KiB blocks.
Bitmap(p) == (p + 32767) \div 32768
Store(p) == 1 + Bitmap(p) + p
DataBlocks == V2[3].last - V2[3].first + 1

PartitionSafety ==
  /\ 5 < EarlyLogStart /\ EarlyLogStart + 239 = EarlyLogEnd
  /\ EarlyLogEnd + 1 = Margin /\ V2[1].first = Margin
  /\ V2[1].first + 131072 = V2[2].first
  /\ V2[2].first + ShngRootBlocks + MinGuardBlocks = V2[3].first
  /\ V2[4].first = BootLogStart /\ V2[4].last = UserdataEnd
  /\ V2[4].last + Margin + 1 = TotalBlocks /\ UserdataEnd < BackupGptStart
  /\ \A i \in 1..4 :
       /\ V2[i].attrs = 0 /\ V2[i].first <= V2[i].last
       /\ V2[i].first % Margin = 0
       /\ \A j \in (i+1)..4 : V2[i].last < V2[j].first
  /\ \A i \in 1..3 : V2[i].last + 1 = V2[i+1].first

\* Store is strictly increasing, including at each extra bitmap block.
MaximalData ==
  /\ DataBlocks = 26807808 /\ Bitmap(DataPages) = 819
  /\ Store(DataPages) = DataBlocks /\ Store(DataPages + 1) > DataBlocks
  /\ V2[3].first + 1 + Bitmap(DataPages) = 4430900
  /\ V2[3].first + Store(DataPages) = BootLogStart

Legacy == {"StandaloneEDL", "DualBootDev"}
Layouts == Legacy \cup {"StandaloneV2"}
LegacyStart(l) == IF l = "DualBootDev" THEN 23658752 ELSE 131328
LegacySafety ==
  /\ Margin + 65536 = 65792 /\ 65792 + 23592960 = LegacyStart("DualBootDev")
  /\ Margin + 131072 = LegacyStart("StandaloneEDL")
  /\ UserdataEnd + 1 - LegacyStart("DualBootDev") = 7587328
  /\ UserdataEnd + 1 - LegacyStart("StandaloneEDL") = 31114752
  /\ \A l \in Legacy :
       LegacyStart(l) + ShngRootBlocks + MinGuardBlocks <= BootLogStart - ExportBlocks(l)

\* Use exercises the existing host, raw Fastboot and runtime paths.
\* A deployment models one invocation, including the final readback.
Installs == {"Install", "Personal"}
Operations == Installs \cup {"Update", "Use"}
MixedTables == {"OldPrimary", "OldBackup", "Hybrid"}
BadPair == MixedTables \cup {"LegacyPair"}
GptCuts == {"TornBackup", "AfterBackup", "ReinstallCut", "TornPrimary", "AfterPrimary"}
PrivateCuts == {"AfterPending", "AfterPages", "AfterBitmap", "TornHeader"}
BadInitReadback == {"ZeroInit", "DirtyInit"}
Cases(op) ==
  CASE op = "Use" -> {"OK"} \cup MixedTables
    [] op = "Update" -> {"OK", "WrongLun", "BadMedia", "BadStore", "SystemMismatch",
                          "ChangedStore", "ChangedGPT", "PersonalRequested"} \cup BadPair
    [] OTHER -> {"OK", "WrongLun", "BadMedia", "MissingMedia", "SameSystem", "Readback", "ChangedGPT",
                 "Reinstall", "BlankDisk"} \cup GptCuts \cup
                (IF op = "Personal" THEN PrivateCuts ELSE BadInitReadback)

VARIABLES layout, operation, fault, phase, writtenRegions, backupsPresent,
          loopSectorSize, earlyLba, runtimeRegion, tx
fixed == <<layout, operation, fault>>
host == <<backupsPresent, loopSectorSize, earlyLba, runtimeRegion>>
vars == <<fixed, phase, writtenRegions, host, tx>>
Dual == layout = "DualBootDev"
Updating == operation = "Update"
Pair(l) == <<l, l>>
NewPair == Pair("StandaloneV2")
InitialPair ==
  CASE fault = "OldPrimary" -> <<"StandaloneEDL", "StandaloneV2">>
    [] fault = "OldBackup" -> <<"StandaloneV2", "StandaloneEDL">>
    [] fault = "Hybrid" -> Pair("Hybrid")
    [] operation = "Use" -> Pair(layout)
    [] fault = "LegacyPair" -> Pair("StandaloneEDL")
    [] Updating \/ fault \in {"Reinstall", "ReinstallCut"} -> NewPair
    [] fault = "BlankDisk" -> Pair("Empty")
    [] OTHER -> Pair("StandaloneEDL")
\* Hybrid denotes a table with legacy userdata and even a single v2 role.
Recognized(pair) == pair[1] = pair[2] /\ pair[1] \in Layouts
Regions == {"SpiNorXblUefi", "GPT", "BackupGPT", "ESP", "UbuntuRootfs", "ShngRoot",
            "GuardGap", "EarlyLog", "BootLog", "DataHeader", "DataPages", "DataBitmap"}
Terminals == {"Done", "Rejected", "Recognized"}
Init ==
  /\ layout \in Layouts
  /\ operation \in IF layout = "StandaloneV2" THEN Operations ELSE {"Use"}
  /\ fault \in Cases(operation)
  /\ phase = IF operation = "Use" THEN "Probe" ELSE "Preflight"
  /\ writtenRegions = {} /\ backupsPresent = FALSE /\ loopSectorSize = 0
  /\ earlyLba = 0 /\ runtimeRegion = "None"
  /\ tx = [gpt |-> InitialPair, header |-> "Original", verified |-> 0, skipped |-> 0]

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
        /\ runtimeRegion' \in {"EarlyLog", "BootLog", "DataStore"} \cup
                               (IF ExportBlocks(layout) > 0 THEN {"Export"} ELSE {})
        /\ earlyLba' \in IF runtimeRegion' = "EarlyLog" THEN {EarlyLogStart, 21, EarlyLogEnd}
                         ELSE {earlyLba}

Preflight ==
  /\ phase = "Preflight" /\ UNCHANGED <<tx, writtenRegions>>
  /\ phase' = CASE fault \in {"WrongLun", "BadMedia"} -> "Rejected"
                [] Updating /\ (tx.gpt # NewPair \/ fault \in {"BadStore", "PersonalRequested"}) -> "Rejected"
                [] OTHER -> "System"

\* Compare each 1 GiB segment and the short tail before extracting it.
\* For a full kit each segment can independently match. Merge histories
\* by verified prefix and total skipped blocks. A failed readback stops.
ChunkBlocks == 262144
PieceSize == IF tx.verified + ChunkBlocks <= ShngRootBlocks THEN ChunkBlocks
             ELSE ShngRootBlocks - tx.verified
Comparisons == CASE Updating -> {fault # "SystemMismatch" \/ PieceSize = ChunkBlocks}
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

\* Q8BINIT2 denotes the complete init-data-v2.bin block (8 bytes of magic
\* and 4088 zero bytes). DirtyInit has the magic but nonzero padding.
DataInitReadback ==
  CASE operation = "Personal" -> "Q8BPEND1"
    [] fault \in BadInitReadback -> fault
    [] OTHER -> "Q8BINIT2"

InstallData ==
  \/ /\ phase = "ClearLogs" /\ phase' = "DataInit" /\ UNCHANGED tx
     /\ writtenRegions' = writtenRegions \cup {"EarlyLog", "BootLog"}
  \/ /\ phase = "DataInit"
     /\ phase' = CASE DataInitReadback \in BadInitReadback \/ fault = "AfterPending" -> "Rejected"
                   [] operation = "Install" -> "ESP"
                   [] OTHER -> "Pages"
     /\ writtenRegions' = writtenRegions \cup {"DataHeader"}
     /\ tx' = [tx EXCEPT !.header = DataInitReadback]
  \/ /\ phase = "Pages" /\ phase' = IF fault = "AfterPages" THEN "Rejected" ELSE "Bitmap"
     /\ writtenRegions' = writtenRegions \cup {"DataPages"} /\ UNCHANGED tx
  \/ /\ phase = "Bitmap" /\ phase' = IF fault = "AfterBitmap" THEN "Rejected" ELSE "Commit"
     /\ writtenRegions' = writtenRegions \cup {"DataBitmap"} /\ UNCHANGED tx
  \/ /\ phase = "Commit" /\ phase' = IF fault = "TornHeader" THEN "Rejected" ELSE "ESP"
     /\ tx' = [tx EXCEPT !.header = IF fault = "TornHeader" THEN "Torn" ELSE "SHNGDATA"]
     /\ UNCHANGED writtenRegions

Publish ==
  \/ /\ phase = "ESP" /\ phase' = IF Updating THEN "Verify" ELSE "BackupGPT"
     /\ writtenRegions' = writtenRegions \cup {"ESP"} /\ UNCHANGED tx
  \/ /\ phase = "BackupGPT" /\ writtenRegions' = writtenRegions \cup {"BackupGPT"}
     /\ tx' = [tx EXCEPT !.gpt[2] = IF fault = "TornBackup" THEN "Invalid" ELSE "StandaloneV2"]
     /\ phase' = IF fault \in {"TornBackup", "AfterBackup", "ReinstallCut"} THEN "Probe" ELSE "PrimaryGPT"
  \/ /\ phase = "PrimaryGPT" /\ writtenRegions' = writtenRegions \cup {"GPT"}
     /\ tx' = [tx EXCEPT !.gpt[1] = IF fault = "TornPrimary" THEN "Invalid" ELSE "StandaloneV2"]
     /\ phase' = IF fault \in {"TornPrimary", "AfterPrimary"} THEN "Probe" ELSE "Verify"
  \/ /\ phase = "Verify" /\ UNCHANGED <<tx, writtenRegions>>
     /\ phase' = IF tx.gpt = NewPair /\ fault \notin {"ChangedStore", "ChangedGPT"} /\
                    tx.header = (CASE Updating -> "Original" [] operation = "Personal" -> "SHNGDATA" [] OTHER -> "Q8BINIT2")
                 THEN "Done" ELSE "Rejected"

Next ==
  /\ UNCHANGED fixed
  /\ \/ Probe
     \/ /\ operation = "Use" /\ UNCHANGED tx /\ (HostStep \/ RuntimeStep)
     \/ /\ operation # "Use" /\ UNCHANGED host
        /\ (Preflight \/ SystemPiece \/ InstallData \/ Publish)
     \/ /\ phase \in Terminals /\ UNCHANGED <<phase, writtenRegions, host, tx>>

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
  /\ layout \in Layouts /\ operation \in Operations /\ fault \in Cases(operation)
  /\ phase \in Terminals \cup {"Host", "Runtime", "Preflight", "System", "ClearLogs", "DataInit",
                             "Pages", "Bitmap", "Commit", "ESP", "BackupGPT", "PrimaryGPT", "Probe", "Verify"}
  /\ writtenRegions \subseteq Regions /\ backupsPresent \in BOOLEAN /\ loopSectorSize \in {0, 512}
  /\ runtimeRegion \in {"None", "EarlyLog", "BootLog", "DataStore", "Export"}
  /\ tx.gpt \in [1..2 -> Layouts \cup {"Hybrid", "Invalid", "Empty"}]
  /\ tx.header \in {"Original", "Q8BINIT2", "Q8BPEND1", "Torn", "SHNGDATA"} \cup BadInitReadback
  /\ 0 <= tx.skipped /\ tx.skipped <= tx.verified /\ tx.verified <= ShngRootBlocks

SpiNorBootloaderImmutable == writtenRegions \cap {"SpiNorXblUefi", "GuardGap"} = {}
DualBootUbuntuImmutable == Dual => writtenRegions \cap {"UbuntuRootfs", "GPT", "BackupGPT"} = {}
EarlyLoggerBounded == earlyLba = 0 \/ (EarlyLogStart <= earlyLba /\ earlyLba <= EarlyLogEnd)
RootImageImmutableAtRuntime == runtimeRegion \notin {"ShngRoot", "GuardGap", "ESP", "GPT", "BackupGPT"}
EspMountSectorSize512 == loopSectorSize # 0 => Dual /\ loopSectorSize = 512
LoopDetachedOnPowerCycle == phase = "Runtime" => loopSectorSize = 0
BackupBeforeMutate ==
  /\ (Dual /\ (writtenRegions # {} \/ loopSectorSize # 0 \/ phase = "Runtime") => backupsPresent)
  /\ (operation # "Use" => ~backupsPresent)

LogIsolation ==
  /\ BootLogStart = 31237888 /\ BootLogBlocks = 32 * Margin
  /\ (layout = "StandaloneV2" => ExportBlocks(layout) = 0 /\ runtimeRegion # "Export")
  /\ (runtimeRegion = "Export" => layout \in Legacy /\ ExportBlocks(layout) = 65536)

AccessCoverage ==
  /\ (phase \in {"Host", "Runtime"} => tx.gpt = Pair(layout))
  /\ (phase = "Host" /\ loopSectorSize = 0 /\ (~Dual \/ backupsPresent) =>
        ENABLED (Next /\ phase' = "Runtime"))
  /\ (phase = "Runtime" =>
        /\ ENABLED (Next /\ phase' = "Runtime" /\ runtimeRegion' = "BootLog")
        /\ ENABLED (Next /\ phase' = "Runtime" /\ runtimeRegion' = "DataStore")
        /\ (ENABLED (Next /\ phase' = "Runtime" /\ runtimeRegion' = "Export")) = (layout \in Legacy))
  /\ (phase = "System" /\ operation \in Installs /\ fault = "OK" =>
        /\ ENABLED (Next /\ tx'.skipped = tx.skipped + PieceSize)
        /\ ENABLED (Next /\ tx'.skipped = tx.skipped /\ "ShngRoot" \in writtenRegions'))

DeploymentSafety ==
  /\ (Updating => writtenRegions \subseteq {"ESP"} /\ tx.header = "Original" /\
                  tx.gpt = InitialPair /\ tx.verified = tx.skipped)
  /\ (operation # "Use" /\ writtenRegions \ {"ShngRoot"} # {} => tx.verified = ShngRootBlocks)
  /\ (phase = "Done" => "ESP" \in writtenRegions /\ tx.gpt = NewPair /\
        (Updating \/ {"DataHeader", "EarlyLog", "BootLog", "BackupGPT", "GPT"} \subseteq writtenRegions))
  /\ (phase = "Done" => ("ShngRoot" \in writtenRegions) = (tx.skipped < ShngRootBlocks))
  /\ (fault \in {"SameSystem", "MissingMedia"} => "ShngRoot" \notin writtenRegions)
  /\ (fault = "BlankDisk" => tx.skipped = 0)
  /\ (fault \in BadPair \cup {"WrongLun", "BadMedia", "BadStore", "PersonalRequested", "SystemMismatch"} =>
        writtenRegions = {})
  /\ (phase = "Recognized" => tx.gpt = NewPair)

DataInitSafety ==
  /\ (operation = "Install" => writtenRegions \cap {"DataPages", "DataBitmap"} = {})
  /\ (tx.header = "Q8BINIT2" => operation = "Install" /\ "DataHeader" \in writtenRegions)
  /\ (tx.header = "Q8BPEND1" => operation = "Personal" /\ "DataHeader" \in writtenRegions)
  /\ (tx.header = "SHNGDATA" => operation = "Personal" /\
        {"DataHeader", "DataPages", "DataBitmap"} \subseteq writtenRegions)
  /\ (phase \in {"Pages", "Bitmap", "Commit"} => tx.header = "Q8BPEND1")
  /\ (operation \in Installs /\ (phase = "ESP" \/ "ESP" \in writtenRegions) =>
        tx.header = (IF operation = "Personal" THEN "SHNGDATA" ELSE "Q8BINIT2"))
  /\ (phase = "Rejected" /\ fault \in PrivateCuts => tx.header \in {"Q8BPEND1", "Torn"} /\ "ESP" \notin writtenRegions)
  /\ (fault \in BadInitReadback => writtenRegions \cap {"ESP", "BackupGPT", "GPT"} = {})

PublicationOrder ==
  [][ /\ ("DataHeader" \in writtenRegions' \ writtenRegions => phase = "DataInit" /\ operation \in Installs)
      /\ ("DataPages" \in writtenRegions' \ writtenRegions => phase = "Pages" /\ tx.header = "Q8BPEND1")
      /\ ("DataBitmap" \in writtenRegions' \ writtenRegions => phase = "Bitmap" /\ "DataPages" \in writtenRegions)
      /\ (phase' = "Pages" => phase = "DataInit" /\ operation = "Personal" /\ tx'.header = "Q8BPEND1")
      /\ (phase' = "Bitmap" => phase = "Pages" /\ "DataPages" \in writtenRegions')
      /\ (phase' = "Commit" => phase = "Bitmap" /\ "DataBitmap" \in writtenRegions')
      /\ (tx'.header # tx.header => phase = "DataInit" \/ (phase = "Commit" /\ tx.header = "Q8BPEND1"))
      /\ (phase' = "ESP" => phase = (CASE Updating -> "System" [] operation = "Personal" -> "Commit"
                                       [] OTHER -> "DataInit"))
      /\ (phase' = "BackupGPT" => phase = "ESP" /\ operation \in Installs)
      /\ (phase' = "PrimaryGPT" => phase = "BackupGPT" /\ tx'.gpt[2] = "StandaloneV2")
      /\ (tx'.gpt[1] # tx.gpt[1] => phase = "PrimaryGPT" /\ "BackupGPT" \in writtenRegions)
      /\ (tx'.gpt[2] # tx.gpt[2] => phase = "BackupGPT")
      /\ (phase' = "Verify" => phase = (IF Updating THEN "ESP" ELSE "PrimaryGPT"))
    ]_vars

\* Every scenario must reach its own outcome under fair host steps.
Expected ==
  CASE fault \in {"OK", "SameSystem", "BlankDisk", "Reinstall"} -> "Done"
    [] fault \in {"AfterPrimary", "ReinstallCut"} -> "Recognized"
    [] OTHER -> "Rejected"
DeploymentResolves ==
  /\ (phase = "Preflight") ~> (phase = Expected)
  /\ (phase = "Probe" /\ operation = "Use") ~> (phase = (IF fault = "OK" THEN "Host" ELSE "Rejected"))
InterruptionCoverage ==
  /\ (phase = "Preflight" /\ fault \in GptCuts) ~> (phase = "Probe")
  /\ (phase = "Preflight" /\ fault = "AfterBackup") ~> (phase = "Probe" /\ tx.gpt[1] # tx.gpt[2])
  /\ (phase = "Preflight" /\ fault = "ReinstallCut") ~> (phase = "Probe" /\ tx.gpt = NewPair /\ "GPT" \notin writtenRegions)
  /\ (phase = "Preflight" /\ fault \in BadInitReadback) ~> (phase = "Rejected" /\ tx.header = fault)
  /\ (phase = "Preflight" /\ fault \in PrivateCuts) ~> (tx.header = "Q8BPEND1")
  /\ (phase = "Preflight" /\ fault = "AfterPages") ~> ("DataPages" \in writtenRegions /\ tx.header = "Q8BPEND1")
  /\ (phase = "Preflight" /\ fault = "AfterBitmap") ~> ("DataBitmap" \in writtenRegions /\ tx.header = "Q8BPEND1")

=============================================================================
