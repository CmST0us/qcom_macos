--------------------------- MODULE M3bDataBoot ---------------------------
EXTENDS Naturals

\* Half-open 4 KiB LUN 0 extents. The 10 GiB logical disk excludes metadata.
Layouts == {"DualBootDev", "StandaloneEDL"}
EarlyFirst == 16
EspFirst == 256
UbuntuFirst == 65792
UbuntuLimit == 23658752
UserFirst(l) == IF l = "DualBootDev" THEN 23658752 ELSE 131328
UserLimit == 31246080
RootBlocks == 4297728
Pages == 10 * 1024 * 256
BitmapBlocks == (Pages + 32767) \div 32768
StoreBlocks == 1 + BitmapBlocks + Pages
Reserve == 1024 * 256
StoreFirst == UserLimit - Reserve - StoreBlocks
LogFirst == UserLimit - 8192
ExportFirst == LogFirst - 65536

Parts == {"MachO", "ADT", "DBRDISK1", "BootArgs", "TrustCache", "MountAddon"}
Resident == 3   \* Source 0 is absent, 1 and 2 are distinct one-shot requests.
Bundle(id) == [p \in Parts |-> id]
Installed(l) == [files |-> Bundle(Resident), policy |-> "ESP", initEmpty |-> (l = "StandaloneEDL"),
                 auto |-> (l = "StandaloneEDL"),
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
BadHeader == {"Foreign", "BadCRC", "WrongPages"}
BeforeWrite == {"HeaderRead", "BlankResume", "ExistingReset", "Consume",
                "Interrupted", "DarwinReturn", "StoreRefused", "ReadOnlyStore"}
ResumeFaults == {"WrongUUID", "WrongHash", "BitmapRead", "Replay", "Reset1", "Reset2"}
NoHandshake == {"ReadOnlySysctl", "WrongPID", "WriteError", "WriteZero"}
Mounted == {"Mounted"}
Executed == Mounted \cup {"Exec"}
Activated == Executed \cup {"PID1"}
Started == Activated \cup {"Service"}
Complete == Started \cup {"MountPhases", "StillRunning"}
Cases(l) ==
  BadLayout \cup BadHeader \cup BeforeWrite \cup ResumeFaults \cup NoHandshake
  \cup {"OK", "BitmapWrite", "BitmapSync", "TornHeader", "HeaderSync",
        "AfterCommit", "Mount", "Exec", "NoService", "MountPhase", "Pid1Exit"}
  \cup (IF l = "DualBootDev" THEN DualFaults \cup BaseFaults ELSE {})

\* Cycle 1 provisions, cycle 2 uses a fresh request or AUTO_BOOT, cycle 3
\* represents all further ordinary standalone boots. One fault per scenario.
VARIABLES layout, fault, esp, cycle, phase, bootNext, file, load, attempts,
          ticket, header, bitmap, clears, evidence
fixed == <<layout, fault, esp>>
loader == <<bootNext, file, load, attempts>>
disk == <<header, bitmap, clears>>
vars == <<fixed, cycle, phase, loader, ticket, disk, evidence>>
Dual == layout = "DualBootDev"
ResumeIssue == ResumeFaults \cup BaseFaults
Issue == CASE cycle = 1 /\ fault \notin ResumeIssue -> fault
           [] cycle = 2 /\ fault \in ResumeIssue -> fault
           [] Dual /\ cycle = 2 /\ fault = "Interrupted" -> "Replay"
           [] OTHER -> "OK"
InitEmpty == Issue # "BlankResume" /\ (esp.initEmpty \/ cycle = 1)
InvalidRequest == Issue \in {"Reset1", "Reset2", "Replay", "Consume"}
Seed == [uuid |-> IF Issue = "WrongUUID" THEN "B" ELSE "A",
         hash |-> IF Issue = "WrongHash" THEN "HashB" ELSE "HashA"]
StoreMode == IF Issue = "ReadOnlyStore" THEN 1 ELSE 2
InitialHeader == CASE fault \in BadHeader -> fault
                   [] fault = "ExistingReset" -> "HashA"
                   [] OTHER -> "Zero"
GeometryOK ==
  LET lun == IF Issue = "WrongLUN" THEN 1 ELSE 0
      reserve == IF Issue = "MovedReserve" THEN 0 ELSE Reserve
      rootLimit == IF Issue = "RootOverlap" THEN StoreFirst ELSE UserFirst(layout) + RootBlocks
  IN /\ lun = 0 /\ Issue # "BadGPT" /\ reserve = Reserve
     /\ rootLimit + 1024 <= UserLimit - reserve - StoreBlocks

Init ==
  /\ layout \in Layouts /\ fault \in Cases(layout) /\ esp = Installed(layout)
  /\ cycle = 1 /\ phase = "Inspect" /\ bootNext = FALSE
  /\ file = 0 /\ load = EmptyLoad /\ attempts = {}
  /\ ticket = "None" /\ header = InitialHeader /\ clears = 0
  /\ bitmap = IF header = "Zero" THEN "Unknown" ELSE "Live"
  /\ evidence = {}

\* BackedUp includes verification of the complete original store extent.
\* The trial file is published and verified before setting BootNext.
Prepare ==
  /\ UNCHANGED <<disk, load, attempts>>
  /\ \/ /\ phase = "Inspect"
        /\ phase' = CASE ~GeometryOK \/ Issue = "HeaderRead" -> "Reset"
                       [] header \notin {"Zero", Seed.hash} -> "Reset"
                       [] ~Dual \/ ~InitEmpty -> "Publish"
                       [] header = "Zero" -> "Backup"
                       [] OTHER -> "Reset"
        /\ UNCHANGED <<ticket, bootNext, file>>
     \/ /\ phase = "Backup"
        /\ ticket' = IF Issue = "Backup" THEN "None" ELSE "BackedUp"
        /\ phase' = IF ticket' = "BackedUp" THEN "Publish" ELSE "Reset"
        /\ UNCHANGED <<bootNext, file>>
     \/ /\ phase = "Publish"
        /\ phase' = CASE Issue = "NoSpace" -> "Reset"
                       [] Dual -> "Arm"
                       [] OTHER -> "Select"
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

\* load.reset represents the effective initialization, never a data-reset
\* argument. A standalone target owns a dedicated window. On every boot
\* the driver can initialize only an entirely zero header.
Authorize ==
  /\ phase = "Authorize" /\ UNCHANGED <<disk, bootNext, file>>
  /\ LET fresh == InitEmpty /\ header = "Zero"
         accept == ~InvalidRequest /\ (~fresh \/ ~Dual \/ ticket = "BackedUp")
     IN /\ ticket' = IF accept /\ fresh THEN "Spent" ELSE ticket
        /\ phase' = IF ~accept \/ Issue = "Interrupted" THEN "Reset" ELSE "DarwinBoot"
        /\ load' = [load EXCEPT !.reset = IF accept /\ fresh THEN 1 ELSE 0]
        /\ attempts' = IF Dual /\ phase' = "DarwinBoot" THEN attempts \cup {load.packed}
                       ELSE attempts

\* UUID selects the APFS provider. Only the logical seed hash and page
\* count are bound by the SHNGDATA v1 header. Kept/volatile is not a resume.
OpenStore ==
  /\ UNCHANGED <<loader, disk, ticket>>
  /\ \/ /\ phase = "DarwinBoot"
        /\ phase' = IF Issue = "DarwinReturn" THEN "Reset" ELSE "Open"
     \/ /\ phase = "Open"
        /\ phase' = CASE Seed.uuid # "A" \/ StoreMode # 2 \/ Issue = "StoreRefused" -> "Reset"
                       [] load.reset = 1 /\ header = "Zero" -> "Clear"
                       [] header = Seed.hash /\ Issue # "BitmapRead" -> "Mount"
                       [] OTHER -> "Reset"

\* PersistOverlay::open writes and syncs the cleared bitmap before the
\* header. A failed final sync can leave a valid, torn or absent header.
Initialize ==
  /\ UNCHANGED <<loader, ticket>>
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
  /\ UNCHANGED <<loader, ticket, header, clears>>
  /\ \/ /\ phase = "Mount"
        /\ phase' = IF Issue = "Mount" THEN "Reset" ELSE "Exec"
        /\ evidence' = IF Issue = "Mount" THEN evidence ELSE evidence \cup Mounted
        /\ bitmap' = IF Issue = "Mount" THEN bitmap ELSE "Live"
     \/ /\ phase = "Exec" /\ UNCHANGED bitmap
        /\ phase' = IF Issue = "Exec" THEN "Reset" ELSE "Handshake"
        /\ evidence' = IF Issue = "Exec" THEN evidence ELSE evidence \cup {"Exec"}
     \/ /\ phase = "Handshake" /\ UNCHANGED bitmap
        /\ phase' \in IF Pid1Write THEN {"Spawn"} ELSE {"Spawn", "Reset"}
        /\ evidence' = IF Pid1Write THEN evidence \cup {"PID1"} ELSE evidence
     \/ /\ phase = "Spawn" /\ UNCHANGED bitmap
        /\ phase' = IF Pid1Write /\ Issue # "NoService" THEN "Observe" ELSE "Reset"
        /\ evidence' = IF Issue = "NoService" THEN evidence ELSE evidence \cup {"Service"}
     \/ /\ phase = "Observe" /\ phase' = "Reset" /\ UNCHANGED bitmap
        /\ evidence' = IF Issue \in {"MountPhase", "Pid1Exit"} THEN evidence ELSE Complete

NextTrial == cycle = 1 /\ fault \in ResumeIssue \cup BadHeader \cup {"OK"} \cup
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

Spec == Init /\ [][Next]_vars /\ WF_vars((phase # "Ubuntu" \/ NextTrial) /\ Next)

TypeOK ==
  /\ layout \in Layouts /\ fault \in Cases(layout) /\ cycle \in 1..3
  /\ phase \in {"Inspect", "Backup", "Publish", "Arm", "Select", "Read", "Delete", "Reopen",
                "Unpack", "Restore", "Verify", "Authorize", "DarwinBoot", "Open", "Clear", "SyncBitmap",
                "WriteHeader", "SyncHeader", "Mount", "Exec", "Handshake", "Spawn",
                "Observe", "Reset", "Ubuntu", "AutoBoot"}
  /\ bootNext \in BOOLEAN /\ file \in 0..2 /\ attempts \subseteq {1, 2}
  /\ load \in [packed : 0..2, deleted : BOOLEAN, absent : BOOLEAN,
               delta : BOOLEAN, base : {"None", "Correct", "Wrong"},
               inputs : [Parts -> 0..Resident], reset : 0..2]
  /\ ticket \in {"None", "BackedUp", "Spent"} /\ clears \in 0..2
  /\ header \in BadHeader \cup {"Zero", "HashA", "HashB"}
  /\ bitmap \in {"Unknown", "Partial", "Written", "Synced", "Live"}
  /\ evidence \subseteq Complete

WindowSafety ==
  /\ 15 < EarlyFirst /\ EarlyFirst + 240 = EspFirst
  /\ IF Dual THEN EspFirst + 65536 = UbuntuFirst /\ UbuntuLimit = UserFirst(layout)
             ELSE EspFirst + 131072 = UserFirst(layout)
  /\ UserFirst(layout) + RootBlocks + 1024 <= StoreFirst
  /\ Pages = 2621440 /\ BitmapBlocks = 80 /\ StoreFirst = 28362415
  /\ StoreFirst + StoreBlocks <= ExportFirst /\ ExportFirst + 65536 = LogFirst
  /\ LogFirst + 8192 = UserLimit /\ UserLimit + 256 = 31246336
  /\ (phase \in {"Clear", "SyncBitmap", "WriteHeader", "SyncHeader", "Mount"} =>
        GeometryOK /\ StoreMode = 2)

OneShot ==
  /\ esp = Installed(layout) /\ esp.initEmpty = ~Dual
  /\ (phase \in {"Ubuntu", "AutoBoot"} => phase = esp.order /\ ~bootNext)
  /\ (bootNext => Dual /\ phase = "Select" /\ file # 0)
  /\ (~Dual => file = 0 /\ attempts = {})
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

DataSafety ==
  /\ (cycle = 1 /\ fault \in BeforeWrite \cup BadLayout \cup BadHeader \cup DualFaults => clears = 0)
  /\ (phase = "Clear" => header = "Zero" /\ load.reset = 1 /\ bitmap # "Live")
  /\ (clears > 0 => ticket = "Spent" /\ InitialHeader = "Zero")
  /\ (clears > 1 => ~Dual /\ fault \in {"BitmapWrite", "BitmapSync", "HeaderSync"})
  /\ (InitialHeader # "Zero" => header = InitialHeader /\ bitmap = "Live")
  /\ (phase = "WriteHeader" => bitmap = "Synced" /\ header = "Zero")
  /\ ((phase = "Mount" \/ evidence # {}) =>
        Seed.uuid = "A" /\ header = Seed.hash /\ bitmap \in {"Synced", "Live"})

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
      /\ (header' # header => phase = "WriteHeader" /\ bitmap = "Synced")
      /\ (bitmap = "Live" => bitmap' = "Live")
      /\ (phase' = "Mount" => IF load.reset = 1 THEN phase = "SyncHeader" ELSE phase = "Open")
    ]_vars

Expected ==
  CASE Issue = "Exec" -> {Mounted}
    [] Issue \in NoHandshake -> {Executed, Executed \cup {"Service"}}
    [] Issue = "NoService" -> {Activated}
    [] Issue \in {"MountPhase", "Pid1Exit"} -> {Started}
    [] ~Dual /\ Issue = "ExistingReset" -> {Complete}
    [] Issue = "OK" /\ (cycle = 1 \/ header = "HashA") -> {Complete}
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
AutoReboots == (~Dual /\ header = "HashA" /\ phase = "AutoBoot") ~> (cycle = 3 /\ evidence = Complete)

=============================================================================
