--------------------------- MODULE M3bDataBoot ---------------------------
EXTENDS Naturals

\* Half-open 4 KiB LUN 0 extents. Only legacy userdata has a 10 GiB
\* store followed by a 1 GiB reserve that includes a 256 MiB export.
Layouts == {"DualBootDev", "StandaloneEDL", "StandaloneV2"}
EarlyFirst == 16
EspFirst == 256
UbuntuFirst == 65792
UbuntuLimit == 23658752
UserFirst(l) == IF l = "DualBootDev" THEN 23658752 ELSE 131328
UserLimit == 31246080
RootBlocks == 4297728
Bitmap(p) == (p + 32767) \div 32768
Window(p) == 1 + Bitmap(p) + p
LogFirst == UserLimit - 8192

Parts == {"MachO", "ADT", "DBRDISK1", "BootArgs", "TrustCache", "MountAddon"}
Resident == 3   \* Source 0 is absent, 1 and 2 are distinct one-shot requests.
Bundle(id) == [p \in Parts |-> id]
Installed(l) == [files |-> Bundle(Resident), policy |-> "ESP", initEmpty |-> (l # "DualBootDev"),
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
V2Mismatch == {"MixedGPT", "WrongCapacity", "LegacySeed", "Snapshot"}
V2StoreFaults == {"ZeroHeader", "ZeroGeneration", "BadReserved", "EmptyBitmap"}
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
  BadLayout \cup BadHeader \cup BeforeWrite \cup ResumeFaults \cup NoHandshake
  \cup InitCuts \cup {"OK", "Mount", "Exec", "NoService", "MountPhase", "Pid1Exit"}
  \cup (IF l = "DualBootDev" THEN DualFaults \cup BaseFaults ELSE {})
  \cup (IF l = "StandaloneV2" THEN V2Mismatch \cup V2StoreFaults \cup {"DirtyInit", "GptBefore", "GptAfter"} ELSE {})

\* Cycle 1 provisions, cycle 2 uses a fresh request or AUTO_BOOT, cycle 3
\* represents all further ordinary standalone boots. One fault per scenario.
VARIABLES layout, origin, fault, esp, cycle, phase, bootNext, file, load, attempts,
          ticket, header, bitmap, clears, evidence
fixed == <<layout, origin, fault, esp>>
loader == <<bootNext, file, load, attempts>>
disk == <<header, bitmap, clears>>
vars == <<fixed, cycle, phase, loader, ticket, disk, evidence>>
Dual == layout = "DualBootDev"
Split == layout = "StandaloneV2"
Pages == IF Split THEN 26806988 ELSE 2621440
Reserve == (IF Split THEN 32 ELSE 1024) * 256
StoreFirst == IF Split THEN 4430080 ELSE UserLimit - Reserve - Window(Pages)
ExportFirst == IF Split THEN LogFirst ELSE LogFirst - 65536
ResumeIssue == ResumeFaults \cup BaseFaults
Issue == CASE fault \in V2Mismatch -> fault
           [] cycle = 1 /\ fault \notin ResumeIssue -> fault
           [] cycle = 2 /\ fault \in ResumeIssue -> fault
           [] Dual /\ cycle = 2 /\ fault = "Interrupted" -> "Replay"
           [] OTHER -> "OK"
InitEmpty == Issue # "BlankResume" /\ (IF Dual THEN cycle = 1 ELSE esp.initEmpty)
InvalidRequest == Issue \in {"Reset1", "Reset2", "Replay", "Consume"}
Seed == [uuid |-> IF Issue = "WrongUUID" THEN "B" ELSE "A",
         hash |-> IF Issue = "WrongHash" THEN "HashB" ELSE "HashA"]
StoreMode == IF Issue = "ReadOnlyStore" THEN 1 ELSE 2
\* Exact 4 KiB Q8BINIT2 block, including zero padding. DirtyInit has the
\* right prefix only. Pending represents an interrupted Q8BPEND1 install.
ResetHeader == IF Split THEN "Q8BINIT2" ELSE "Zero"
InitialHeader == CASE fault = "ZeroHeader" -> "Zero"
                   [] fault \in BadHeader \cup {"DirtyInit"} -> fault
                   [] origin # "Blank" \/ fault = "ExistingReset" -> "HashA"
                   [] OTHER -> ResetHeader
\* Synced is a durable but empty bitmap. Live includes at least one page.
InitialBitmap == CASE fault = "EmptyBitmap" -> "Synced"
                   [] InitialHeader = ResetHeader -> "Unknown"
                   [] OTHER -> "Live"
\* Corrupt fields are independent of the seed: these cases still match HashA.
Generation == IF fault = "ZeroGeneration" THEN 0 ELSE 1
ReservedZero == fault # "BadReserved"
ResumeMetadataOK == ~Split \/ (Generation > 0 /\ ReservedZero /\ bitmap = "Live")
Resumable == header = "HashA" /\ ResumeMetadataOK
GeometryOK ==
  LET lun == IF Issue = "WrongLUN" THEN 1 ELSE 0
      reserve == IF Issue = "MovedReserve" THEN (IF Split THEN 1024 ELSE 32) * 256 ELSE Reserve
      pages == IF Issue = "LegacySeed" THEN 2621440 ELSE Pages
      rootLimit == IF Issue = "RootOverlap" THEN StoreFirst ELSE UserFirst(layout) + RootBlocks
  IN /\ lun = 0 /\ Issue \notin {"BadGPT", "MixedGPT", "WrongCapacity", "Snapshot"}
     /\ reserve = Reserve /\ rootLimit + 1024 <= StoreFirst
     /\ StoreFirst + Window(pages) = UserLimit - reserve

Init ==
  /\ layout \in Layouts /\ esp = Installed(layout)
  /\ origin \in IF Split THEN {"Blank", "Private", "Preserved"} ELSE {"Blank"}
  /\ fault \in IF origin = "Blank" THEN Cases(layout) \ V2StoreFaults
                ELSE {"OK", "GptAfter"} \cup ResumeFaults \cup V2StoreFaults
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

\* The effective reset requires both init-empty and the layout's exact
\* authorization block. A data-reset request cannot substitute for either.
Authorize ==
  /\ phase = "Authorize" /\ UNCHANGED <<disk, bootNext, file>>
  /\ LET fresh == InitEmpty /\ header = ResetHeader
         accept == ~InvalidRequest /\ (~fresh \/ ~Dual \/ ticket = "BackedUp")
     IN /\ ticket' = IF accept /\ fresh THEN "Spent" ELSE ticket
        /\ phase' = IF ~accept \/ Issue = "Interrupted" THEN "Reset" ELSE "DarwinBoot"
        /\ load' = [load EXCEPT !.reset = IF accept /\ fresh THEN 1 ELSE 0]
        /\ attempts' = IF Dual /\ phase' = "DarwinBoot" THEN attempts \cup {load.packed}
                       ELSE attempts

\* Large disks require direct mode and a stable GPT both before opening
\* the overlay and before publishing it. A rejected store stays offline.
Opened == IF Split THEN "CheckGPT" ELSE "Mount"
OpenStore ==
  /\ UNCHANGED <<loader, disk, ticket>>
  /\ \/ /\ phase = "DarwinBoot"
        /\ phase' = IF Issue = "DarwinReturn" THEN "Reset" ELSE "Open"
     \/ /\ phase = "Open"
        /\ phase' = CASE ~GeometryOK \/ Seed.uuid # "A" \/ StoreMode # 2 -> "Reset"
                       [] Issue \in {"GptBefore", "HeaderRead", "StoreRefused"} -> "Reset"
                       [] load.reset = 1 /\ header = ResetHeader -> "Clear"
                       [] header = Seed.hash /\ ResumeMetadataOK /\
                          Issue \notin {"BitmapRead", "BitmapTail"} -> Opened
                       [] OTHER -> "Reset"
     \/ /\ phase = "CheckGPT"
        /\ phase' = IF Issue = "GptAfter" THEN "Reset" ELSE "Mount"

\* PersistOverlay::open writes and syncs the cleared bitmap before the
\* header. On a failed sync even a valid header can have no live pages.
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
                          [] Issue = "HeaderSync" -> {ResetHeader, "Zero", "BadCRC", Seed.hash}
                          [] OTHER -> {Seed.hash}
        /\ phase' = IF Issue = "TornHeader" THEN "Reset" ELSE "SyncHeader"
     \/ /\ phase = "SyncHeader" /\ UNCHANGED disk
        /\ phase' = IF Issue \in {"HeaderSync", "AfterCommit"} THEN "Reset" ELSE Opened

\* A service exec can be observed even without a successful PID 1 write.
\* Keep each witness of this boot across the return to Ubuntu.
Sysctl == [pid |-> IF Issue = "WrongPID" THEN 2 ELSE 1,
           write |-> Issue # "ReadOnlySysctl", ok |-> Issue # "WriteError",
           value |-> IF Issue = "WriteZero" THEN 0 ELSE 1]
Pid1Write == Sysctl.pid = 1 /\ Sysctl.write /\ Sysctl.ok /\ Sysctl.value # 0
Launch ==
  /\ UNCHANGED <<loader, ticket, header, clears>>
  \* A successful normal mount includes the first persisted page. The
  \* AfterCommit cut covers a restart before any page becomes present.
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

\* An explicit engineering reinstall is an alternative to a plain reboot
\* after an initialization cut. Only DataInit writes the new marker.
CanReinstall == Split /\ cycle = 1 /\ fault \in InitCuts /\ phase = "AutoBoot"
Reinstall ==
  /\ UNCHANGED <<loader, ticket, bitmap, clears, evidence>>
  /\ \/ /\ CanReinstall /\ phase' = "Reinstall" /\ UNCHANGED <<header, cycle>>
     \/ /\ phase = "Reinstall" /\ header' = "Q8BINIT2" /\ phase' = "Inspect" /\ cycle' = 2

Next ==
  /\ UNCHANGED fixed
  /\ \/ /\ UNCHANGED <<cycle, evidence>>
        /\ (Prepare \/ Firmware \/ Authorize \/ OpenStore \/ Initialize)
     \/ /\ UNCHANGED cycle /\ Launch
     \/ Restart
     \/ Reinstall

Spec == Init /\ [][Next]_vars /\ WF_vars((phase # "Ubuntu" \/ NextTrial) /\ Next)

TypeOK ==
  /\ layout \in Layouts /\ fault \in Cases(layout) /\ cycle \in 1..3
  /\ origin \in {"Blank", "Private", "Preserved"}
  /\ phase \in {"Inspect", "Backup", "Publish", "Arm", "Select", "Read", "Delete", "Reopen",
                "Unpack", "Restore", "Verify", "Authorize", "DarwinBoot", "Open", "Clear", "SyncBitmap",
                "WriteHeader", "SyncHeader", "CheckGPT", "Mount", "Exec", "Handshake", "Spawn",
                "Observe", "Reset", "Ubuntu", "AutoBoot", "Reinstall"}
  /\ bootNext \in BOOLEAN /\ file \in 0..2 /\ attempts \subseteq {1, 2}
  /\ load \in [packed : 0..2, deleted : BOOLEAN, absent : BOOLEAN,
               delta : BOOLEAN, base : {"None", "Correct", "Wrong"},
               inputs : [Parts -> 0..Resident], reset : 0..2]
  /\ ticket \in {"None", "BackedUp", "Spent"} /\ clears \in 0..2
  /\ header \in BadHeader \cup {"Zero", "HashA", "HashB", "Q8BINIT2", "DirtyInit"}
  /\ bitmap \in {"Unknown", "Partial", "Written", "Synced", "Live"}
  /\ evidence \subseteq Complete

WindowSafety ==
  /\ 15 < EarlyFirst /\ EarlyFirst + 240 = EspFirst
  /\ IF Dual THEN EspFirst + 65536 = UbuntuFirst /\ UbuntuLimit = UserFirst(layout)
             ELSE EspFirst + 131072 = UserFirst(layout)
  /\ UserFirst(layout) + RootBlocks + 1024 <= StoreFirst
  /\ StoreFirst + Window(Pages) <= ExportFirst
  /\ IF Split
        THEN /\ Pages = 26806988 /\ Bitmap(Pages) = 819 /\ Window(Pages) = 26807808
             /\ UserFirst(layout) + RootBlocks + 1024 = StoreFirst
             /\ StoreFirst + Window(Pages) = LogFirst /\ StoreFirst + Window(Pages + 1) > LogFirst
             /\ Reserve = 8192 /\ ExportFirst = LogFirst
        ELSE /\ Pages = 2621440 /\ Bitmap(Pages) = 80 /\ StoreFirst = 28362415
             /\ Reserve = 262144 /\ ExportFirst + 65536 = LogFirst
  /\ LogFirst + 8192 = UserLimit /\ UserLimit + 256 = 31246336
  /\ (phase \in {"Clear", "SyncBitmap", "WriteHeader", "SyncHeader", "CheckGPT", "Mount"} =>
        GeometryOK /\ StoreMode = 2)

OneShot ==
  /\ esp = Installed(layout) /\ esp.initEmpty = ~Dual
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

DataSafety ==
  /\ (cycle = 1 /\ fault \in BeforeWrite \cup BadLayout \cup BadHeader \cup DualFaults => clears = 0)
  /\ (phase = "Clear" => InitEmpty /\ header = ResetHeader /\ load.reset = 1 /\ bitmap # "Live")
  /\ (clears > 0 => ticket = "Spent" /\ InitialHeader = ResetHeader)
  /\ (clears > 1 => ~Dual /\ fault \in (IF Split THEN InitCuts ELSE {"BitmapWrite", "BitmapSync", "HeaderSync"}))
  /\ (InitialHeader # ResetHeader => header = InitialHeader /\ bitmap = InitialBitmap)
  /\ (phase = "WriteHeader" => bitmap = "Synced" /\ header = ResetHeader)
  /\ ((phase \in {"CheckGPT", "Mount"} \/ evidence # {}) =>
        Seed.uuid = "A" /\ header = Seed.hash /\ bitmap \in {"Synced", "Live"})

DirectStoreSafety ==
  /\ (origin # "Blank" => Split /\ clears = 0 /\ ticket = "None" /\ header = InitialHeader /\ bitmap = InitialBitmap)
  /\ (phase = "CheckGPT" => Split)
  /\ (Issue \in V2Mismatch \cup {"GptBefore"} => clears = 0 /\ evidence = {} /\ phase # "Clear")
  /\ (Issue \in {"GptAfter", "BitmapTail"} => phase # "Mount" /\ evidence = {})
  /\ (fault = "Pending" => clears = 0 /\ header = "Pending" /\ evidence = {})

V2InitSafety ==
  /\ (Split /\ phase = "Clear" => header = "Q8BINIT2" /\ InitEmpty)
  /\ (Split /\ phase \in {"CheckGPT", "Mount"} =>
        Generation > 0 /\ ReservedZero /\ (bitmap = "Live" \/ (load.reset = 1 /\ bitmap = "Synced")))
  /\ (fault \in V2StoreFaults \cup {"DirtyInit"} \/ (Split /\ Issue = "BlankResume") =>
        clears = 0 /\ ticket = "None" /\ load.reset = 0 /\ evidence = {} /\
        phase \notin {"Clear", "CheckGPT", "Mount", "Reinstall"})
  /\ (CanReinstall =>
        /\ ENABLED (Next /\ phase' = "Inspect")
        /\ ENABLED (Next /\ phase' = "Reinstall"))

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
      /\ (header' # header => (phase = "WriteHeader" /\ bitmap = "Synced") \/
                              (phase = "Reinstall" /\ header' = "Q8BINIT2"))
      /\ (phase' = "Reinstall" => CanReinstall /\ bitmap # "Live")
      /\ (Split /\ phase = "Open" /\ (header = "Zero" \/ (header = "HashA" /\ bitmap # "Live")) =>
           phase' = "Reset")
      /\ (bitmap = "Live" => bitmap' = "Live")
      /\ (phase' = Opened => phase = (IF load.reset = 1 THEN "SyncHeader" ELSE "Open"))
      /\ (Split /\ phase' = "Mount" => phase = "CheckGPT" /\ Issue # "GptAfter")
    ]_vars

Expected ==
  CASE Issue = "Exec" -> {Mounted}
    [] Issue \in NoHandshake -> {Executed, Executed \cup {"Service"}}
    [] Issue = "NoService" -> {Activated}
    [] Issue \in {"MountPhase", "Pid1Exit"} -> {Started}
    [] ~Dual /\ Issue = "ExistingReset" -> {Complete}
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
V2Boot ==
  (Split /\ phase = "Inspect" /\ cycle = 1 /\ fault = "OK") ~>
    (cycle = 1 /\ evidence = Complete /\ clears = (IF origin = "Blank" THEN 1 ELSE 0))
V2Refusal ==
  /\ (Split /\ phase = "Inspect" /\ fault \in V2Mismatch \cup V2StoreFaults \cup {"Pending", "DirtyInit"}) ~>
       (phase = "AutoBoot" /\ evidence = {} /\ clears = 0)
  /\ (phase = "Inspect" /\ Issue = "GptAfter") ~> (phase = "CheckGPT" /\ Issue = "GptAfter")
  /\ (phase = "CheckGPT" /\ Issue = "GptAfter") ~> (phase = "AutoBoot" /\ evidence = {} /\ cycle = 1)
V2Reinstall ==
  /\ (Split /\ phase = "Inspect" /\ cycle = 1 /\ fault \in InitCuts) ~>
       (CanReinstall /\ clears = 1 /\ evidence = {})
  /\ (phase = "Reinstall") ~> (cycle = 2 /\ clears = 2 /\ evidence = Complete)

=============================================================================
