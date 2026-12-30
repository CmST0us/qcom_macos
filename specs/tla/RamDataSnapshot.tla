--------------------------- MODULE RamDataSnapshot ---------------------------
EXTENDS Naturals, Sequences

\* Absolute, half-open 4 KiB ranges on dual-boot LUN 0. Logical block 0
\* is the commit record. Split the compressed stream at each physical gap.
Sda3 == [lo |-> 23658752, hi |-> 31246080]
RootBlocks == 4297728
GuardBlocks == 1024
Data == [lo |-> 28362415, hi |-> 30983936]
Logs == [lo |-> 31172352, hi |-> 31246080]
First == <<27957504, 28133632, 30999040>>
Limit == <<28123392, 28362240, 31031552>>
Areas == 1..3
HeaderBlock == [lo |-> First[1], hi |-> First[1] + 1]
Start(i) == IF i = 1 THEN HeaderBlock.hi ELSE First[i]
Room(i) == Limit[i] - Start(i)
Capacity == Room(1) + Room(2) + Room(3)
Length(parts, i) == IF i \in DOMAIN parts THEN parts[i].hi - parts[i].lo ELSE 0
Blocks(parts) == Length(parts, 1) + Length(parts, 2) + Length(parts, 3)
Inside(r, i) == First[i] <= r.lo /\ r.lo < r.hi /\ r.hi <= Limit[i]
Safe(r) ==
    /\ Sda3.lo + RootBlocks + GuardBlocks <= r.lo /\ r.hi <= Sda3.hi
    /\ (r.hi <= Data.lo \/ Data.hi <= r.lo) /\ r.hi <= Logs.lo
    /\ \E i \in Areas : Inside(r, i)

\* Vary one setup/auth argument at a time, independently of the selector.
Required == [session |-> "setup", trace |-> "auth", ram |-> 1, persist |-> 0,
             compressor |-> 2, loginTrace |-> 1, logReserve |-> 1024, memoryMiB |-> 12256]
Invalid == [session |-> "signin", trace |-> "login", ram |-> 0, persist |-> 2,
            compressor |-> 0, loginTrace |-> 2, logReserve |-> 0, memoryMiB |-> 6144]
BadRequest == DOMAIN Required \cup {"WrongLun", "WrongBlock", "WrongLab", "MissingKey",
                                   "MissingArg", "DuplicateArg", "WrongArg"}
Dirty == {"HostDirty", "KernelDirty"}
Retry == {"Resave", "ResavePartial"}
ShutdownFaults == {"Abnormal", "Sync", "Unmount", "Drain", "LateDirty", "CutBody", "NoSpace",
                   "NoRecords", "BodySync", "BodyReadBack", "BeforeHeader", "TornHeader", "FuaFailed"}
RestoreFaults == {"RestoreArg", "OtherSeed", "TagReplay", "OtherSnapshot", "BadHeader",
                  "LongBody", "ShortRead", "CorruptBody", "WrongDigest", "DecodeFailed"}
EvidenceFaults == {"NoFile", "StaleFile", "NoSaveRead", "NoRestoreRead",
                   "NoDisplay1", "NoDisplay2", "SameBoot", "StoreGap"}
LoginFaults == {"NoManual1", "NoManual2", "OldObservation", "OtherUser", "NoDesktop1", "NoDesktop2"}
Finished == {"Off", "Rejected", "DisplayPassed", "DesktopPassed"}

VARIABLES goal, fault, area, needed, boot, saved, phase, seen, media, parts, payload, header
scenario == <<goal, fault, area, needed>>
disk == <<parts, payload, header>>
vars == <<scenario, boot, saved, phase, seen, media, disk>>

\* Snapshot is opt-in. Empty functions/sequences represent absent fields/args.
Desktop == goal = "desktop"
Profile == [k \in DOMAIN Required |-> IF k = fault THEN Invalid[k] ELSE Required[k]]
Mode == IF fault = "Default" THEN "off" ELSE IF boot = 1 \/ fault \in Retry THEN "save" ELSE "restore"
Trial == IF Mode = "off" \/ fault = "MissingKey" THEN [k \in {} |-> ""]
         ELSE [snapshot |-> Mode]
Q8s == CASE Mode = "off" \/ fault = "MissingArg" -> <<>>
         [] fault = "DuplicateArg" -> <<1, 1>>
         [] fault = "WrongArg" -> <<2>>
         [] OTHER -> IF Mode = "save" \/ fault = "RestoreArg" THEN <<1>> ELSE <<2>>
UseLab == IF fault = "WrongLab" THEN ~Desktop ELSE Desktop
Lab == IF UseLab THEN <<1>> ELSE <<>>
Tag == IF boot = 1 \/ fault = "TagReplay" THEN "SaveTag" ELSE "RestoreTag"
Lun == IF fault = "WrongLun" THEN 1 ELSE 0
BlockBytes == IF fault = "WrongBlock" THEN 512 ELSE 4096
Authorized ==
    /\ Trial = [snapshot |-> Mode]
    /\ ((Mode = "save" /\ Q8s = <<1>>) \/ (Mode = "restore" /\ Q8s = <<2>>))
    /\ Profile = Required /\ Lun = 0 /\ BlockBytes = 4096
    /\ Lab = (IF Desktop THEN <<1>> ELSE <<>>)

Volume(id) == [seed |-> id, file |-> "Absent", revision |-> 0]
Initial == [seed_identity |-> Volume("A"), ram_seed_identity |-> Volume("B"),
            SHNGDATA |-> Volume("Original"), RAM |-> Volume("Empty")]
Seed == IF Desktop THEN media.ram_seed_identity ELSE media.seed_identity
RestoreSeed == IF fault = "OtherSeed" THEN Volume("Changed") ELSE Seed
Target == IF Profile.ram = 1 /\ Profile.persist = 0 THEN "RAM" ELSE "SHNGDATA"
Written == Blocks(parts)
Blank == parts = <<>> /\ header.status = "Empty"
HostZero == IF fault = "HostDirty" THEN Areas \ {area} ELSE Areas
KernelZero == IF fault = "KernelDirty" THEN HostZero \ {area} ELSE HostZero
FinalZero == IF fault = "LateDirty" THEN KernelZero \ {area} ELSE KernelZero
Quiescent == {"HostZero", "KernelZero", "Sync", "Unmount", "Drain", "Rechecked"} \subseteq seen

Init ==
    /\ goal \in {"desktop", "display"}
    /\ fault \in {"OK", "Default"} \cup BadRequest \cup Dirty \cup ShutdownFaults \cup Retry
                 \cup RestoreFaults \cup EvidenceFaults \cup (IF Desktop THEN LoginFaults ELSE {})
    /\ area \in IF fault \in Dirty \cup {"LateDirty", "CutBody", "ResavePartial"} THEN Areas ELSE {0}
    /\ needed \in CASE fault = "OK" -> {1, Room(1), Room(1) + 1, Room(1) + Room(2),
                                        Room(1) + Room(2) + 1, Capacity}
                    [] fault = "NoSpace" -> {Capacity + 1}
                    [] fault = "NoRecords" -> {0}
                    [] OTHER -> {Capacity}
    /\ boot = 1 /\ saved = [k \in {} |-> ""] /\ phase = "Host" /\ seen = {} /\ media = Initial
    /\ parts = <<>> /\ payload = Initial.RAM /\ header = [status |-> "Empty"]

Move(to, events) == phase' = to /\ seen' = seen \cup events
Reject == Move("Rejected", {})
Prepare ==
    /\ UNCHANGED disk
    /\ \/ /\ phase = "Host" /\ UNCHANGED media
          /\ IF Mode = "off" THEN Move("Off", {})
             ELSE IF Authorized /\ HostZero = Areas /\ Blank THEN Move("Kernel", {"HostZero"})
             ELSE Reject
       \/ /\ phase = "Kernel"
          /\ IF KernelZero = Areas /\ Blank
             THEN /\ media' = [media EXCEPT ![Target] = Seed]
                  /\ Move("Run", {"KernelZero"})
             ELSE UNCHANGED media /\ Reject

\* Save writes a tagged file. Restore reads it before a distinct RAM edit.
File == CASE fault = "NoFile" -> "Absent"
          [] fault = "StaleFile" -> "Previous"
          [] OTHER -> Tag
Run ==
    /\ phase = "Run" /\ UNCHANGED disk
    /\ media' = [media EXCEPT ![Target].revision = boot, ![Target].file = IF boot = 1 THEN File ELSE @]
    /\ IF boot = 1
       THEN Move(IF fault = "Abnormal" THEN "ColdBoot" ELSE "Sync",
                 IF media'.RAM.file = Tag /\ fault # "NoSaveRead" THEN {"Marked"} ELSE {})
       ELSE Move("Verify", IF media.RAM.file = header.source /\ fault # "NoRestoreRead" THEN {"ReadBack"} ELSE {})

Shutdown ==
    /\ phase \in {"Sync", "Unmount", "Drain", "BodySync", "BodyReadBack"}
    /\ UNCHANGED <<media, disk>>
    /\ IF fault = phase THEN Move("ColdBoot", {})
       ELSE Move(CASE phase = "Sync" -> "Unmount"
                   [] phase = "Unmount" -> "Drain"
                   [] phase = "Drain" -> "Measure"
                   [] phase = "BodySync" -> "BodyReadBack"
                   [] OTHER -> "Commit", {phase})

\* The first encoding pass checks capacity before any write. Scan all
\* three areas again after sizing, even if both boot-time checks passed.
Measure ==
    /\ phase = "Measure" /\ UNCHANGED <<media, disk>>
    /\ IF needed > 0 /\ needed <= Capacity /\ FinalZero = Areas /\ Blank
       THEN Move("Write", {"Rechecked"}) ELSE Move("ColdBoot", {})

\* One transfer per extent. Power loss can leave even the complete body
\* with no usable commit record.
Write ==
    /\ phase = "Write" /\ UNCHANGED <<media, header>>
    /\ LET i == Len(parts) + 1
           left == needed - Written
           count == IF left < Room(i) THEN left ELSE Room(i)
       IN /\ parts' = Append(parts, [lo |-> Start(i), hi |-> Start(i) + count])
          /\ payload' = media.RAM
          /\ Move(IF fault \in {"CutBody", "ResavePartial"} /\ area = i THEN "ColdBoot"
                  ELSE IF count = left THEN "BodySync" ELSE "Write", {})

\* Digests are opaque equality witnesses for a complete compressed image.
Digest(volume, n) == <<volume, n>>
Commit ==
    /\ phase = "Commit" /\ UNCHANGED <<media, parts, payload>>
    /\ header' = CASE fault \in {"BeforeHeader", "FuaFailed"} -> header
                   [] fault = "TornHeader" -> [status |-> "Torn"]
                   [] OTHER -> [status |-> "Valid", range |-> HeaderBlock, fua |-> TRUE,
                                 seed |-> media.RAM.seed, source |-> Tag,
                                 blocks |-> Written, digest |-> Digest(payload, Written)]
    /\ Move("ColdBoot", {})

\* Retain an independent host receipt. Login observations are tag-specific
\* and cannot affect the contents or success of the shutdown transaction.
Capture ==
    [tag |-> Tag, id |-> IF fault = "SameBoot" THEN 1 ELSE boot,
     display |-> fault # <<"NoDisplay1", "NoDisplay2">>[boot],
     desktop |-> Desktop /\ fault # <<"NoDesktop1", "NoDesktop2">>[boot],
     user |-> IF ~Desktop THEN "None" ELSE IF boot = 2 /\ fault = "OtherUser" THEN "Other" ELSE "Preset",
     observed |-> CASE ~Desktop \/ fault = <<"NoManual1", "NoManual2">>[boot] -> "None"
                    [] boot = 2 /\ fault = "OldObservation" -> "SaveTag"
                    [] OTHER -> Tag,
     store |-> media.SHNGDATA]
ColdBoot ==
    /\ phase = "ColdBoot" /\ boot' = 2 /\ UNCHANGED disk
    /\ saved' = [capture |-> Capture, report |-> IF fault = "OtherSnapshot"
                    THEN [header EXCEPT !.digest = Digest(Volume("Other"), Written)] ELSE header]
    /\ media' = [media EXCEPT !.RAM = Initial.RAM]
    /\ Move(IF fault \in Retry THEN "Host" ELSE "CheckHeader", {})

\* Bind the new request to the save receipt, then validate the image itself.
Committed == header.status = "Valid"
HeaderOK ==
    IF ~Committed THEN FALSE
    ELSE LET n == IF fault = "LongBody" THEN Capacity + 1 ELSE header.blocks
         IN /\ fault # "BadHeader" /\ n > 0 /\ n <= Capacity
            /\ header.seed = RestoreSeed.seed /\ header.source # Tag
            /\ header.source = saved.capture.tag /\ header = saved.report
ReadPayload == IF fault = "CorruptBody" THEN [payload EXCEPT !.file = "Damaged"] ELSE payload
BodyOK ==
    /\ Written = header.blocks /\ fault # "ShortRead"
    /\ Digest(ReadPayload, Written) =
          (IF fault = "WrongDigest" THEN Digest(Volume("Other"), Written) ELSE header.digest)
Restore ==
    /\ UNCHANGED disk
    /\ \/ /\ phase = "CheckHeader" /\ UNCHANGED media
          /\ IF Authorized /\ HeaderOK THEN Move("CheckBody", {"Bound"}) ELSE Reject
       \/ /\ phase = "CheckBody" /\ UNCHANGED media
          /\ IF BodyOK THEN Move("Load", {"DigestOK"}) ELSE Reject
       \/ /\ phase = "Load"
          /\ IF fault = "DecodeFailed" THEN UNCHANGED media /\ Reject
             ELSE /\ media' = [media EXCEPT !.RAM = ReadPayload]
                  /\ Move("Mount", {"Loaded"})
       \/ /\ phase = "Mount" /\ UNCHANGED media /\ Move("Run", {"Mounted"})

Manual(c) == c.desktop /\ c.observed = c.tag /\ c.user = "Preset"
PairOK ==
    /\ saved.capture.id # Capture.id /\ saved.capture.tag # Capture.tag
    /\ saved.capture.display /\ Capture.display /\ {"Marked", "ReadBack"} \subseteq seen
    /\ LET before == IF fault = "StoreGap" THEN Volume("Other") ELSE media.SHNGDATA
       IN Initial.SHNGDATA = saved.capture.store /\ saved.capture.store = before /\ before = Capture.store
Verify ==
    /\ phase = "Verify" /\ UNCHANGED <<media, disk>>
    /\ IF ~PairOK THEN Reject
       ELSE IF ~Desktop THEN Move("DisplayPassed", {})
       ELSE IF Manual(saved.capture) /\ Manual(Capture) THEN Move("DesktopPassed", {})
       ELSE Reject

Next ==
    /\ UNCHANGED scenario
    /\ \/ /\ UNCHANGED <<boot, saved>>
          /\ (Prepare \/ Run \/ Shutdown \/ Measure \/ Write \/ Commit \/ Restore \/ Verify)
       \/ ColdBoot
       \/ /\ phase \in Finished /\ UNCHANGED vars
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

WindowSafety ==
    /\ Capacity + 1 = 427008 /\ Logs.hi = Sda3.hi /\ Data.hi = Sda3.hi - 1024 * 256
    /\ Data.lo + 1 + 80 + 10 * 1024 * 256 = Data.hi /\ Logs.lo + 65536 + 8192 = Logs.hi
    /\ Safe(HeaderBlock) /\ HeaderBlock.hi = HeaderBlock.lo + 1
    /\ \A i \in Areas : Safe([lo |-> First[i], hi |-> Limit[i]])
    /\ Limit[1] < First[2] /\ Limit[2] <= Data.lo /\ Data.hi <= First[3]
    /\ Len(parts) <= 3 /\ Written <= Capacity /\ Written <= needed
    /\ \A i \in DOMAIN parts :
          /\ Inside(parts[i], i) /\ Safe(parts[i]) /\ HeaderBlock.hi <= parts[i].lo
          /\ parts[i].lo = Start(i)
          /\ (i < Len(parts) => parts[i].hi = Limit[i])

SaveOnly ==
    /\ (phase = "Off" => DOMAIN Trial = {} /\ Q8s = <<>> /\ Blank)
    /\ (fault \in BadRequest \cup Dirty => Blank /\ media = Initial)
    /\ (~Blank => Quiescent /\ HostZero = Areas /\ KernelZero = Areas /\ FinalZero = Areas
                  /\ Lun = 0 /\ BlockBytes = 4096 /\ Profile = Required)
    /\ (Committed => header.fua /\ header.range = HeaderBlock /\ {"BodySync", "BodyReadBack"} \subseteq seen
                     /\ header.blocks = needed /\ Written = needed /\ header.seed = Seed.seed)
    /\ (fault \in ShutdownFaults \cup {"ResavePartial"} => ~Committed)
    /\ (fault \in {"NoSpace", "NoRecords", "LateDirty"} => Blank)
    /\ (boot = 2 /\ fault \in {"CutBody", "ResavePartial"} => Len(parts) = area)
    /\ (boot = 2 /\ fault = "TornHeader" => header.status = "Torn")
    /\ (boot = 2 /\ fault \in RestoreFaults \cup {"Resave"} => Committed)

WriteOrder ==
    [][ /\ (disk' # disk => boot = 1 /\ Mode = "save" /\ Authorized /\ Quiescent
                             /\ header.status = "Empty" /\ phase \in {"Write", "Commit"})
        /\ (parts' # parts => phase = "Write" /\ Len(parts') = Len(parts) + 1
                              /\ SubSeq(parts', 1, Len(parts)) = parts /\ Written' > Written
                              /\ payload' = media.RAM)
        /\ (phase' = "Sync" => phase = "Run" /\ boot = 1)
        /\ (phase' = "Unmount" => phase = "Sync")
        /\ (phase' = "Drain" => phase = "Unmount")
        /\ (phase' = "Measure" => phase = "Drain")
        /\ (phase' = "Write" => phase \in {"Measure", "Write"})
        /\ (phase' = "BodySync" => phase = "Write" /\ Written' = needed)
        /\ (phase' = "BodyReadBack" => phase = "BodySync" /\ "BodySync" \in seen')
        /\ (phase' = "Commit" => phase = "BodyReadBack" /\ "BodyReadBack" \in seen')
        /\ (header' # header => phase = "Commit" /\ UNCHANGED <<parts, payload>>)
        /\ (boot = 2 => UNCHANGED disk)
      ]_vars

Isolation ==
    /\ media.SHNGDATA = Initial.SHNGDATA /\ media.seed_identity = Initial.seed_identity
    /\ media.ram_seed_identity = Initial.ram_seed_identity
    /\ (media.RAM # Initial.RAM => Target = "RAM" /\ media.RAM.seed = Seed.seed)
    /\ (phase = "Run" /\ boot = 2 => media.RAM = payload)
    /\ (phase = "Verify" => media.RAM.revision = 2 /\ payload.revision = 1)

NoFallback ==
    /\ (boot = 2 /\ media.RAM # Initial.RAM =>
          /\ Authorized /\ Mode = "restore" /\ HeaderOK /\ BodyOK
          /\ {"Bound", "DigestOK", "Loaded"} \subseteq seen)
    /\ (phase = "Mount" => media.RAM = payload /\ "Loaded" \in seen)
    /\ (boot = 2 /\ phase = "Run" => "Mounted" \in seen)
    /\ (boot = 2 /\ fault \in ShutdownFaults \cup RestoreFaults \cup Retry =>
          media.RAM = Initial.RAM /\ "Mounted" \notin seen)

Acceptance ==
    /\ (phase \in {"DisplayPassed", "DesktopPassed"} =>
          boot = 2 /\ "Mounted" \in seen /\ payload.file = "SaveTag" /\ PairOK)
    /\ (phase = "DesktopPassed" =>
          /\ Desktop /\ Lab = <<1>> /\ Seed.seed = "B" /\ saved.capture.user = Capture.user
          /\ saved.capture.observed = "SaveTag" /\ Capture.observed = "RestoreTag"
          /\ saved.capture.desktop /\ Capture.desktop)
    /\ (phase = "DisplayPassed" => ~Desktop /\ Lab = <<>> /\ Seed.seed = "A")
    /\ (phase \in Finished /\ fault \in ShutdownFaults \cup RestoreFaults => boot = 2)
    /\ (phase \in Finished /\ fault \in Retry => boot = 2 /\ ~Blank /\ Authorized)
    /\ (phase \in Finished /\ fault \in EvidenceFaults \cup LoginFaults => "Mounted" \in seen)

Expected == CASE fault = "Default" -> "Off"
              [] fault = "OK" -> IF Desktop THEN "DesktopPassed" ELSE "DisplayPassed"
              [] OTHER -> "Rejected"
Resolves == <>(phase = Expected)
=============================================================================
