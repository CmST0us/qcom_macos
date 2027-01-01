--------------------------- MODULE PersistentDataBoot ---------------------------
EXTENDS Naturals
CONSTANT UfsPages

\* Half-open 4 KiB LUN 0 extents. Only legacy userdata has a 10 GiB
\* store followed by a 1 GiB reserve that includes a 256 MiB export.
Layouts == {"DualBootDev", "StandaloneEDL", "NativeAPFS"}
EarlyFirst == 16
EspFirst == 256
UbuntuFirst == 65792
UbuntuLimit == 23658752
UserFirst(l) == IF l = "DualBootDev" THEN 23658752 ELSE 131328
RootBlocks == 4297728
Bitmap(p) == (p + 32767) \div 32768
Window(p) == 1 + Bitmap(p) + p

Parts == {"MachO", "ADT", "DBRDISK1", "BootArgs", "TrustCache", "MountAddon"}
Resident == 3   \* Source 0 is absent, 1 and 2 are distinct one-shot requests.
Bundle(id) == [p \in Parts |-> id]
Installed(l) == [files |-> IF l = "NativeAPFS" THEN [Bundle(Resident) EXCEPT !.DBRDISK1 = 0]
                            ELSE Bundle(Resident),
                 policy |-> "ESP", initEmpty |-> (l = "StandaloneEDL"),
                 auto |-> (l # "DualBootDev"),
                 order |-> IF l = "DualBootDev" THEN "Ubuntu" ELSE "AutoBoot"]
EmptyLoad == [packed |-> 0, deleted |-> FALSE, absent |-> FALSE,
              delta |-> FALSE, base |-> "None", inputs |-> Bundle(0), reset |-> 0]
BadMap == {"MapCount", "MapOffset", "MapTail"}
BadEnvelope == {"QFB2", "LZ4", "Length", "Footer"} \cup BadMap \cup (Parts \ {"MachO"})
BadRestored == {"CRC", "MachO"}
BadPack == BadEnvelope \cup BadRestored
BaseIO == {"BaseMissing", "BaseSize", "BaseRead", "BaseSeek"}
BaseFaults == BaseIO \cup {"WrongBase"}
DualFaults == BadPack \cup {"Backup", "NoSpace", "ArmInterrupted", "Read", "Delete", "StillPresent", "Reopen"}
BadLayout == {"WrongLUN", "BadGPT", "RootOverlap", "MovedReserve"}
BadNativeArgs == {"NoAPFS", "LegacySeed", "InitEmpty", "RAM", "Snapshot", "Reset1", "Reset2"}
BadNativeDisk == {"MixedGPT", "WrongCapacity", "OldDataType", "BadRootVersion"}
BadNX == {"Zero", "SHNGDATA", "Q8BINIT2", "BadChecksum", "WrongBlockSize", "ShortContainer"}
BadVolume == {"NoVolume", "ForeignVolume", "ReadOnlyVolume", "AmbiguousVolume", "StaleDevice"}
NativeDenials == BadNativeArgs \cup BadNativeDisk \cup BadLayout \cup BadNX \cup BadVolume
NativeTransient == {"GptBefore", "GptAfter", "ReadNX", "WindowRefused", "ReadOnlyStore", "PublishFailed"}
SetupCuts == {"BeforeAccount", "AfterAccount"}
InitCuts == {"BitmapWrite", "BitmapSync", "TornHeader", "HeaderSync", "AfterCommit"}
BadHeader == {"Foreign", "BadCRC", "WrongPages", "Pending"}
BeforeWrite == {"HeaderRead", "BlankResume", "ExistingReset", "Consume",
                "Interrupted", "DarwinReturn", "StoreRefused", "ReadOnlyStore"}
ResumeFaults == {"WrongUUID", "WrongHash", "BitmapRead", "BitmapTail", "Replay", "Reset1", "Reset2"}
NoHandshake == {"ReadOnlySysctl", "WrongPID", "WriteError", "WriteZero"}
Mounted == {"Mounted"}
Executed == Mounted \cup {"Exec"}
Activated == Executed \cup {"PID1"}
Started == Activated \cup {"Service"}
Complete == Started \cup {"MountPhases", "StillRunning"}
Cases(l) ==
  BadLayout \cup NoHandshake \cup {"OK", "Mount", "Exec", "NoService", "MountPhase", "Pid1Exit"}
  \cup (IF l = "NativeAPFS" THEN NativeDenials \cup NativeTransient \cup SetupCuts
        ELSE BadHeader \cup BeforeWrite \cup ResumeFaults \cup InitCuts)
  \cup (IF l = "DualBootDev" THEN DualFaults \cup BaseFaults ELSE {})

\* Cycle 1 provisions, cycle 2 uses a fresh request or AUTO_BOOT, cycle 3
\* represents all further ordinary standalone boots. One fault per scenario.
VARIABLES layout, capacity, origin, fault, esp, cycle, phase, bootNext, file, load, attempts,
          ticket, header, bitmap, clears, account, evidence
fixed == <<layout, capacity, origin, fault, esp>>
loader == <<bootNext, file, load, attempts>>
disk == <<header, bitmap, clears, account>>
vars == <<fixed, cycle, phase, loader, ticket, disk, evidence>>
Dual == layout = "DualBootDev"
Native == layout = "NativeAPFS"
UserLimit == (capacity \div 256 - 1) * 256
LogFirst == UserLimit - 8192
DataFirst == UserFirst("NativeAPFS") + RootBlocks + 1024
Pages == IF Native THEN LogFirst - DataFirst ELSE 2621440
Reserve == (IF Native THEN 32 ELSE 1024) * 256
DataSpan == IF Native THEN Pages ELSE Window(Pages)
StoreFirst == IF Native THEN DataFirst ELSE UserLimit - Reserve - DataSpan
ExportFirst == IF Native THEN LogFirst ELSE LogFirst - 65536
ResumeIssue == ResumeFaults \cup BaseFaults
Issue == CASE Native /\ fault \in NativeDenials -> fault
           [] cycle = 1 /\ (Native \/ fault \notin ResumeIssue) -> fault
           [] ~Native /\ cycle = 2 /\ fault \in ResumeIssue -> fault
           [] Dual /\ cycle = 2 /\ fault = "Interrupted" -> "Replay"
           [] OTHER -> "OK"
InitEmpty == Issue # "BlankResume" /\ (IF Dual THEN cycle = 1 ELSE esp.initEmpty)
InvalidRequest == Issue \in {"Reset1", "Reset2", "Replay", "Consume"}
Seed == [uuid |-> IF Issue = "WrongUUID" THEN "B" ELSE "A",
         hash |-> IF Issue = "WrongHash" THEN "HashB" ELSE "HashA"]
StoreMode == IF Issue = "ReadOnlyStore" THEN 1 ELSE 2
\* Only development disks contain an overlay header and bitmap. For
\* APFS the first block is classified at open, before publishing media.
InitialHeader == CASE Native -> IF fault \in BadNX THEN fault ELSE "NXSB"
                   [] fault \in BadHeader -> fault
                   [] fault = "ExistingReset" -> "HashA"
                   [] OTHER -> "Zero"
InitialBitmap == CASE Native -> "Absent"
                   [] InitialHeader = "Zero" -> "Unknown"
                   [] OTHER -> "Live"
Resumable == IF Native THEN fault \notin NativeDenials ELSE header = "HashA"
GeometryOK ==
  LET lun == IF Issue = "WrongLUN" THEN 1 ELSE 0
      reserve == IF Issue = "MovedReserve" THEN (IF Native THEN 1024 ELSE 32) * 256 ELSE Reserve
      rootLimit == IF Issue = "RootOverlap" THEN StoreFirst ELSE UserFirst(layout) + RootBlocks
  IN /\ lun = 0 /\ Issue \notin BadNativeDisk \cup {"BadGPT"}
     /\ reserve = Reserve /\ rootLimit + 1024 <= StoreFirst
     /\ StoreFirst + DataSpan = UserLimit - reserve

Init ==
  /\ layout \in Layouts /\ esp = Installed(layout)
  /\ capacity \in IF Native THEN {UfsPages, DataFirst + 8192 + 512, UfsPages + 269}
                  ELSE {UbuntuLimit + 7587328 + 256}
  /\ origin \in IF Native THEN {"Blank", "Preserved"} ELSE {"Blank"}
  /\ fault \in IF origin = "Preserved" THEN Cases(layout) \ SetupCuts ELSE Cases(layout)
  /\ account = IF origin = "Preserved" THEN "Existing" ELSE "Empty"
  /\ cycle = 1 /\ phase = "Inspect" /\ bootNext = FALSE
  /\ file = 0 /\ load = EmptyLoad /\ attempts = {}
  /\ ticket = "None" /\ header = InitialHeader /\ clears = 0
  /\ bitmap = InitialBitmap
  /\ evidence = {}

\* BackedUp includes verification of the complete original store extent.
\* The trial file is published and verified before setting BootNext.
Prepare ==
  /\ UNCHANGED <<disk, load, attempts>>
  /\ \/ /\ phase = "Inspect"
        /\ phase' = CASE ~Dual -> "Select"
                       [] ~GeometryOK \/ Issue = "HeaderRead" -> "Reset"
                       [] header \notin {"Zero", Seed.hash} -> "Reset"
                       [] ~InitEmpty -> "Publish"
                       [] header = "Zero" -> "Backup"
                       [] OTHER -> "Reset"
        /\ UNCHANGED <<ticket, bootNext, file>>
     \/ /\ phase = "Backup"
        /\ ticket' = IF Issue = "Backup" THEN "None" ELSE "BackedUp"
        /\ phase' = IF ticket' = "BackedUp" THEN "Publish" ELSE "Reset"
        /\ UNCHANGED <<bootNext, file>>
     \/ /\ phase = "Publish"
        /\ phase' = IF Issue = "NoSpace" THEN "Reset" ELSE "Arm"
        /\ file' = IF phase' = "Arm" THEN (IF Issue = "Replay" THEN 1 ELSE cycle) ELSE 0
        /\ UNCHANGED <<ticket, bootNext>>
     \/ /\ phase = "Arm" /\ phase' = "Select"
        /\ bootNext' = (Issue # "ArmInterrupted") /\ UNCHANGED <<ticket, file>>

\* QFB2 and both delta formats are consumed before unpacking. QFD3 adds a
\* bounded block table. Reject invalid maps before touching the baseline.
Firmware ==
  /\ UNCHANGED <<disk, ticket, attempts>>
  /\ \/ /\ phase = "Select" /\ bootNext' = FALSE /\ UNCHANGED file
        /\ phase' = CASE bootNext /\ file # 0 -> "Read"
                       [] esp.auto -> "Authorize"
                       [] OTHER -> esp.order
        /\ load' = IF esp.auto THEN [EmptyLoad EXCEPT !.inputs = esp.files] ELSE load
     \/ /\ phase = "Read" /\ phase' = "Delete"
        /\ \E delta \in (IF Issue \in (BaseFaults \cup BadMap) THEN {TRUE} ELSE BOOLEAN) :
             load' = [load EXCEPT !.packed = IF Issue = "Read" THEN 0 ELSE file,
                                  !.delta = delta]
        /\ UNCHANGED <<bootNext, file>>
     \/ /\ phase = "Delete" /\ phase' = "Reopen"
        /\ file' \in CASE Issue = "Delete" -> {0, file}
                        [] Issue = "StillPresent" -> {file}
                        [] OTHER -> {0}
        /\ load' = [load EXCEPT !.deleted = (Issue # "Delete")]
        /\ UNCHANGED bootNext
     \/ /\ phase = "Reopen"
        /\ load' = [load EXCEPT !.absent = (file = 0 /\ Issue # "Reopen")]
        /\ phase' = IF load.packed # 0 /\ load.deleted /\ load'.absent
                    THEN "Unpack" ELSE "Reset"
        /\ UNCHANGED <<bootNext, file>>
     \/ /\ phase = "Unpack"
        /\ phase' = CASE Issue \in BadEnvelope -> "Reset"
                       [] load.delta -> "Restore"
                       [] OTHER -> "Verify"
        /\ UNCHANGED <<load, bootNext, file>>
     \/ /\ phase = "Restore"
        /\ phase' = IF Issue \in BaseIO THEN "Reset" ELSE "Verify"
        /\ load' = IF Issue \in BaseIO THEN load
                   ELSE [load EXCEPT !.base = IF Issue = "WrongBase" THEN "Wrong" ELSE "Correct"]
        /\ UNCHANGED <<bootNext, file>>
     \/ /\ phase = "Verify"
        /\ phase' = IF Issue \in BadRestored \/ load.base = "Wrong" THEN "Reset" ELSE "Authorize"
        /\ load' = IF phase' = "Authorize" THEN [load EXCEPT !.inputs = Bundle(load.packed)]
                   ELSE load
        /\ UNCHANGED <<bootNext, file>>

\* Only a development layout can spend a reset authorization. A native
\* request never falls through to the legacy initializer, including on error.
Authorize ==
  /\ phase = "Authorize" /\ UNCHANGED <<disk, bootNext, file>>
  /\ LET fresh == ~Native /\ InitEmpty /\ header = "Zero"
         accept == IF Native THEN Issue \notin BadNativeArgs
                   ELSE ~InvalidRequest /\ (~fresh \/ ~Dual \/ ticket = "BackedUp")
     IN /\ ticket' = IF accept /\ fresh THEN "Spent" ELSE ticket
        /\ phase' = IF ~accept \/ Issue = "Interrupted" THEN "Reset" ELSE "DarwinBoot"
        /\ load' = [load EXCEPT !.reset = IF accept /\ fresh THEN 1 ELSE 0]
        /\ attempts' = IF Dual /\ phase' = "DarwinBoot" THEN attempts \cup {load.packed}
                       ELSE attempts

\* Filter by physical provider and write capability, including volume
\* groups with foreign or read-only siblings. Require one distinct match.
Volumes == CASE Issue = "NoVolume" -> {}
             [] Issue = "ForeignVolume" -> {"Foreign"}
             [] Issue = "ReadOnlyVolume" -> {"ReadOnly"}
             [] Issue = "AmbiguousVolume" -> {"Local", "Second"}
             [] OTHER -> {"Local", "Foreign", "ReadOnly"}
Candidates == Volumes \ {"Foreign", "ReadOnly"}

OpenStore ==
  /\ UNCHANGED <<loader, disk, ticket>>
  /\ \/ /\ phase = "DarwinBoot"
        /\ phase' = IF Issue = "DarwinReturn" THEN "Reset" ELSE "Open"
     \/ /\ phase = "Open"
        /\ phase' = CASE ~GeometryOK \/ StoreMode # 2 -> "Reset"
                       [] Native -> IF Issue = "GptBefore" THEN "Reset" ELSE "ReadNX"
                       [] Seed.uuid # "A" \/ Issue \in {"HeaderRead", "StoreRefused"} -> "Reset"
                       [] load.reset = 1 /\ header = "Zero" -> "Clear"
                       [] header = Seed.hash /\ Issue \notin {"BitmapRead", "BitmapTail"} -> "Mount"
                       [] OTHER -> "Reset"
     \/ /\ phase = "ReadNX"
        /\ phase' = IF Issue = "ReadNX" \/ header # "NXSB" THEN "Reset" ELSE "CheckGPT"
     \/ /\ phase = "CheckGPT"
        /\ phase' = IF Issue \in {"GptAfter", "WindowRefused", "PublishFailed"} THEN "Reset" ELSE "ResolveVolume"
     \/ /\ phase = "ResolveVolume"
        /\ phase' = IF Candidates = {"Local"} /\ Issue # "StaleDevice" THEN "Mount" ELSE "Reset"

\* PersistOverlay::open writes and syncs the cleared bitmap before the
\* header. On a failed sync even a valid header can have no live pages.
Initialize ==
  /\ ~Native /\ UNCHANGED <<loader, ticket, account>>
  /\ \/ /\ phase = "Clear" /\ clears' = clears + 1 /\ UNCHANGED header
        /\ bitmap' = IF Issue = "BitmapWrite" THEN "Partial" ELSE "Written"
        /\ phase' = IF Issue = "BitmapWrite" THEN "Reset" ELSE "SyncBitmap"
     \/ /\ phase = "SyncBitmap" /\ UNCHANGED <<header, clears>>
        /\ bitmap' = IF Issue = "BitmapSync" THEN bitmap ELSE "Synced"
        /\ phase' = IF Issue = "BitmapSync" THEN "Reset" ELSE "WriteHeader"
     \/ /\ phase = "WriteHeader" /\ UNCHANGED <<bitmap, clears>>
        /\ header' \in CASE Issue = "TornHeader" -> {"BadCRC"}
                          [] Issue = "HeaderSync" -> {"Zero", "BadCRC", Seed.hash}
                          [] OTHER -> {Seed.hash}
        /\ phase' = IF Issue = "TornHeader" THEN "Reset" ELSE "SyncHeader"
     \/ /\ phase = "SyncHeader" /\ UNCHANGED disk
        /\ phase' = IF Issue \in {"HeaderSync", "AfterCommit"} THEN "Reset" ELSE "Mount"

\* A service exec can be observed even without a successful PID 1 write.
\* Keep each witness of this boot across the return to Ubuntu.
Sysctl == [pid |-> IF Issue = "WrongPID" THEN 2 ELSE 1,
           write |-> Issue # "ReadOnlySysctl", ok |-> Issue # "WriteError",
           value |-> IF Issue = "WriteZero" THEN 0 ELSE 1]
Pid1Write == Sysctl.pid = 1 /\ Sysctl.write /\ Sysctl.ok /\ Sysctl.value # 0
Launch ==
  /\ UNCHANGED <<loader, ticket, header, clears, account>>
  /\ \/ /\ phase = "Mount"
        /\ phase' = IF Issue = "Mount" THEN "Reset" ELSE "Exec"
        /\ evidence' = IF Issue = "Mount" THEN evidence ELSE evidence \cup Mounted
        /\ bitmap' = IF Native \/ Issue = "Mount" THEN bitmap ELSE "Live"
     \/ /\ phase = "Exec" /\ UNCHANGED bitmap
        /\ phase' = IF Issue = "Exec" THEN "Reset" ELSE "Handshake"
        /\ evidence' = IF Issue = "Exec" THEN evidence ELSE evidence \cup {"Exec"}
     \/ /\ phase = "Handshake" /\ UNCHANGED bitmap
        /\ phase' \in IF Pid1Write THEN {"Spawn"} ELSE {"Spawn", "Reset"}
        /\ evidence' = IF Pid1Write THEN evidence \cup {"PID1"} ELSE evidence
     \/ /\ phase = "Spawn" /\ UNCHANGED bitmap
        /\ phase' = IF Pid1Write /\ Issue # "NoService" THEN "Observe" ELSE "Reset"
        /\ evidence' = IF Issue = "NoService" THEN evidence ELSE evidence \cup {"Service"}
     \/ /\ phase = "Observe" /\ UNCHANGED bitmap
        /\ phase' = IF Native /\ Issue \notin {"MountPhase", "Pid1Exit"}
                    THEN (IF account = "Empty" THEN "SetupAssistant" ELSE "SignIn")
                    ELSE "Reset"
        /\ evidence' = IF Issue \in {"MountPhase", "Pid1Exit"} THEN evidence ELSE Complete

\* Only the on-board Setup Assistant can create the first account. Cut
\* immediately before or after its durable commit, then retry AUTO_BOOT.
FirstLogin ==
  /\ UNCHANGED <<loader, ticket, header, bitmap, clears, evidence, cycle>>
  /\ \/ /\ phase = "SetupAssistant"
        /\ account' = IF Issue = "BeforeAccount" THEN account ELSE "Created"
        /\ phase' = IF Issue \in SetupCuts THEN "Reset" ELSE "SignIn"
     \/ /\ phase = "SignIn" /\ phase' = "Reset" /\ UNCHANGED account

NextTrial == ~Native /\ cycle = 1 /\ fault \in ResumeIssue \cup BadHeader \cup {"OK"} \cup
                                    (IF Dual THEN {"Interrupted"} ELSE {})
Restart ==
  /\ UNCHANGED <<disk, ticket, file, attempts, bootNext>>
  /\ \/ /\ phase = "Reset" /\ phase' = IF Dual THEN "Select" ELSE "AutoBoot"
        /\ load' = EmptyLoad /\ UNCHANGED <<cycle, evidence>>
     \/ /\ phase = "Ubuntu" /\ ~NextTrial /\ phase' = "Select"
        /\ UNCHANGED <<cycle, load, evidence>>
     \/ /\ (phase = "AutoBoot" \/ (phase = "Ubuntu" /\ NextTrial))
        /\ phase' = "Inspect" /\ cycle' = IF cycle = 3 THEN 3 ELSE cycle + 1
        /\ evidence' = {} /\ load' = EmptyLoad

Next ==
  /\ UNCHANGED fixed
  /\ \/ /\ UNCHANGED <<cycle, evidence>>
        /\ (Prepare \/ Firmware \/ Authorize \/ OpenStore \/ Initialize)
     \/ /\ UNCHANGED cycle /\ Launch
     \/ Restart
     \/ FirstLogin

Spec == Init /\ [][Next]_vars /\ WF_vars((phase # "Ubuntu" \/ NextTrial) /\ Next)

TypeOK ==
  /\ layout \in Layouts /\ fault \in Cases(layout) /\ cycle \in 1..3
  /\ origin \in {"Blank", "Preserved"}
  /\ phase \in {"Inspect", "Backup", "Publish", "Arm", "Select", "Read", "Delete", "Reopen",
                "Unpack", "Restore", "Verify", "Authorize", "DarwinBoot", "Open", "Clear", "SyncBitmap",
                "WriteHeader", "SyncHeader", "ReadNX", "CheckGPT", "ResolveVolume", "Mount", "Exec", "Handshake", "Spawn",
                "Observe", "SetupAssistant", "SignIn", "Reset", "Ubuntu", "AutoBoot"}
  /\ bootNext \in BOOLEAN /\ file \in 0..2 /\ attempts \subseteq {1, 2}
  /\ load \in [packed : 0..2, deleted : BOOLEAN, absent : BOOLEAN,
               delta : BOOLEAN, base : {"None", "Correct", "Wrong"},
               inputs : [Parts -> 0..Resident], reset : 0..2]
  /\ ticket \in {"None", "BackedUp", "Spent"} /\ clears \in 0..2
  /\ header \in BadHeader \cup BadNX \cup {"HashA", "HashB", "NXSB"}
  /\ bitmap \in {"Unknown", "Partial", "Written", "Synced", "Live", "Absent"}
  /\ account \in {"Existing", "Empty", "Created"}
  /\ evidence \subseteq Complete

WindowSafety ==
  /\ 15 < EarlyFirst /\ EarlyFirst + 240 = EspFirst
  /\ IF Dual THEN EspFirst + 65536 = UbuntuFirst /\ UbuntuLimit = UserFirst(layout)
             ELSE EspFirst + 131072 = UserFirst(layout)
  /\ UserFirst(layout) + RootBlocks + 1024 <= StoreFirst
  /\ StoreFirst + DataSpan <= ExportFirst
  /\ IF Native
        THEN /\ Pages > 0 /\ Pages % 256 = 0 /\ DataSpan = Pages
             /\ UserFirst(layout) + RootBlocks + 1024 = StoreFirst
             /\ StoreFirst + Pages = LogFirst
             /\ Reserve = 8192 /\ ExportFirst = LogFirst
        ELSE /\ Pages = 2621440 /\ Bitmap(Pages) = 80 /\ StoreFirst = 28362415
             /\ Reserve = 262144 /\ ExportFirst + 65536 = LogFirst
  /\ LogFirst + 8192 = UserLimit /\ UserLimit + 256 = capacity - (capacity % 256)
  /\ (phase \in {"Clear", "SyncBitmap", "WriteHeader", "SyncHeader", "ReadNX", "CheckGPT", "Mount"} =>
        GeometryOK /\ StoreMode = 2)

OneShot ==
  /\ esp = Installed(layout) /\ esp.initEmpty = (~Dual /\ ~Native)
  /\ (phase \in {"Ubuntu", "AutoBoot"} => phase = esp.order /\ ~bootNext)
  /\ (bootNext => Dual /\ phase = "Select" /\ file # 0)
  /\ (~Dual => file = 0 /\ attempts = {} /\ phase \notin {"Backup", "Publish", "Arm"} /\ ticket # "BackedUp")
  /\ (fault \in DualFaults => attempts = {})
  /\ (Dual /\ phase \in {"Unpack", "Restore", "Verify", "Authorize", "DarwinBoot"} =>
        file = 0 /\ load.packed # 0 /\ load.deleted /\ load.absent /\ ~bootNext)
  /\ (phase = "DarwinBoot" =>
        /\ Issue \notin DualFaults
        /\ IF Dual THEN load.inputs = Bundle(cycle) /\ cycle \in attempts
                   ELSE load.inputs = esp.files)
  /\ (load.reset # 0 => load.reset = 1 /\ ticket = "Spent" /\ (~Dual \/ cycle = 1))

DeltaSafety ==
  /\ (load.delta => Dual)
  /\ (phase = "Restore" => load.delta /\ Issue \notin BadEnvelope)
  /\ (load.base # "None" => load.delta /\ load.deleted /\ load.absent /\ file = 0)
  /\ (load.delta /\ phase \in {"Authorize", "DarwinBoot"} => load.base = "Correct")
  /\ (Issue \in BaseFaults =>
        /\ attempts = {1} /\ clears = 1 /\ header = "HashA" /\ bitmap = "Live"
        /\ load.inputs = Bundle(0) /\ load.reset = 0 /\ evidence = {}
        /\ (phase = "Ubuntu" => file = 0 /\ ~bootNext))

DataSafety == ~Native =>
  /\ (cycle = 1 /\ fault \in BeforeWrite \cup BadLayout \cup BadHeader \cup DualFaults => clears = 0)
  /\ (phase = "Clear" => InitEmpty /\ header = "Zero" /\ load.reset = 1 /\ bitmap # "Live")
  /\ (clears > 0 => ticket = "Spent" /\ InitialHeader = "Zero")
  /\ (clears > 1 => ~Dual /\ fault \in {"BitmapWrite", "BitmapSync", "HeaderSync"})
  /\ (InitialHeader # "Zero" => header = InitialHeader /\ bitmap = InitialBitmap)
  /\ (phase = "WriteHeader" => bitmap = "Synced" /\ header = "Zero")
  /\ ((phase = "Mount" \/ evidence # {}) =>
        Seed.uuid = "A" /\ header = Seed.hash /\ bitmap \in {"Synced", "Live"})
  /\ (fault = "Pending" => clears = 0 /\ header = "Pending" /\ evidence = {})

NativeSafety == Native =>
  /\ ticket = "None" /\ clears = 0 /\ load.reset = 0 /\ bitmap = "Absent"
  /\ header = InitialHeader /\ ~InitEmpty /\ esp.files.DBRDISK1 = 0 /\ load.inputs.DBRDISK1 = 0
  /\ phase \notin {"Clear", "SyncBitmap", "WriteHeader", "SyncHeader", "Ubuntu"}
  /\ (phase \in {"CheckGPT", "ResolveVolume", "Mount"} \/ evidence # {} =>
        GeometryOK /\ StoreMode = 2 /\ header = "NXSB" /\ Issue \notin BadNativeArgs)
  /\ (phase = "Mount" \/ evidence # {} => Candidates = {"Local"} /\ Issue # "StaleDevice")
  /\ (Issue \in NativeDenials \cup NativeTransient => phase # "Mount" /\ evidence = {})
  /\ (phase = "SetupAssistant" => account = "Empty" /\ origin = "Blank" /\ evidence = Complete)
  /\ (phase = "SignIn" => account # "Empty" /\ evidence = Complete)
  /\ (origin = "Preserved" <=> account = "Existing")
  /\ (phase = "AutoBoot" /\ cycle = 1 /\ fault \in SetupCuts =>
        account = (IF fault = "BeforeAccount" THEN "Empty" ELSE "Created"))

WriteOrder ==
  [][ /\ (ticket' = "BackedUp" /\ ticket # ticket' => phase = "Backup" /\ header = "Zero")
      /\ (ticket = "Spent" => ticket' = "Spent")
      /\ (ticket' = "Spent" /\ ticket # ticket' => phase = "Authorize" /\ (~Dual \/ ticket = "BackedUp"))
      /\ (bootNext' => phase = "Arm" /\ file # 0 /\ file' = file)
      /\ (phase' = "Read" => phase = "Select" /\ bootNext /\ ~bootNext')
      /\ (phase' = "Delete" => phase = "Read")
      /\ (phase' = "Reopen" => phase = "Delete")
      /\ (phase' = "Unpack" => phase = "Reopen")
      /\ (phase' = "Restore" => phase = "Unpack" /\ load.delta)
      /\ (phase' = "Verify" => phase = (IF load.delta THEN "Restore" ELSE "Unpack"))
      /\ (phase' = "Authorize" => phase = (IF Dual THEN "Verify" ELSE "Select"))
      /\ (phase' = "DarwinBoot" => phase = "Authorize" /\ (~Dual \/ load.packed \notin attempts))
      /\ (phase' = "Clear" => phase = "Open" /\ ticket = "Spent")
      /\ (phase' = "WriteHeader" => phase = "SyncBitmap")
      /\ (header' # header => ~Native /\ phase = "WriteHeader" /\ bitmap = "Synced")
      /\ (bitmap = "Live" => bitmap' = "Live")
      /\ (phase' = "ReadNX" => Native /\ phase = "Open" /\ Issue # "GptBefore")
      /\ (phase' = "CheckGPT" => Native /\ phase = "ReadNX" /\ header = "NXSB")
      /\ (phase' = "ResolveVolume" => Native /\ phase = "CheckGPT" /\ Issue # "GptAfter")
      /\ (phase' = "Mount" => IF Native THEN phase = "ResolveVolume"
                             ELSE phase = (IF load.reset = 1 THEN "SyncHeader" ELSE "Open"))
      /\ (account' # account => Native /\ phase = "SetupAssistant" /\ account = "Empty" /\ account' = "Created")
    ]_vars

Expected ==
  CASE Issue = "Exec" -> {Mounted}
    [] Issue \in NoHandshake -> {Executed, Executed \cup {"Service"}}
    [] Issue = "NoService" -> {Activated}
    [] Issue \in {"MountPhase", "Pid1Exit"} -> {Started}
    [] (~Dual /\ Issue = "ExistingReset") \/ Issue \in SetupCuts -> {Complete}
    [] Issue = "OK" /\ (cycle = 1 \/ Resumable) -> {Complete}
    [] OTHER -> {{}}
Checkpoints ==
  /\ (phase = "Exec" => evidence = Mounted)
  /\ (phase = "Handshake" => evidence = Executed)
  /\ (phase = "Spawn" => evidence = (IF Pid1Write THEN Activated ELSE Executed))
  /\ (phase = "Observe" => evidence = Started)
  /\ (phase \in {"Reset", "Ubuntu", "AutoBoot"} => evidence \in Expected)
  /\ (phase = "Ubuntu" /\ evidence = Complete => cycle \in attempts /\ file = 0)

BootResolves == (phase = "Inspect") ~> (phase = esp.order)
FreshAndResume == NextTrial ~> (cycle = 2 /\ phase = esp.order /\
                               evidence = (IF fault = "OK" THEN Complete ELSE {}))
AutoReboots == (~Dual /\ Resumable /\ phase = "AutoBoot") ~> (cycle = 3 /\ evidence = Complete)
NativeBoot ==
  /\ (Native /\ phase = "Inspect" /\ Issue = "OK") ~> (phase = "SignIn")
  /\ (Native /\ phase = "Inspect" /\ origin = "Blank" /\ cycle = 1 /\ fault = "OK") ~>
        (cycle = 1 /\ phase = "SetupAssistant")
  /\ (Native /\ phase = "AutoBoot" /\ fault \in NativeTransient \cup SetupCuts /\ cycle = 1) ~>
        (cycle = 2 /\ phase = "SignIn" /\ account # "Empty")
NativeRefusal ==
  /\ (Native /\ phase = "Inspect" /\ Issue \in NativeDenials \cup NativeTransient) ~>
       (phase = "AutoBoot" /\ evidence = {} /\ clears = 0)
  /\ (Native /\ phase = "Inspect" /\ Issue = "GptAfter") ~> (phase = "CheckGPT" /\ Issue = "GptAfter")
  /\ (Native /\ phase = "Inspect" /\ fault \in BadNX) ~> (phase = "ReadNX")
  /\ (Native /\ phase = "Inspect" /\ fault \in BadVolume) ~> (phase = "ResolveVolume")

=============================================================================
