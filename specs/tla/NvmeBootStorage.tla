--------------------------- MODULE NvmeBootStorage ---------------------------
EXTENDS Integers, FiniteSets

\* Native LBAs split at MiB boundaries so even the 4 TB / 512 B case
\* fits TLC arithmetic. Only partition boundaries round down to whole MiB.
Lba(m, s) == [mib |-> m, sector |-> s]
Sizes(bps) == {Lba(262144, 0), Lba(262144, 1),
               Lba(488386, 352256 \div bps), Lba(3815447, 876544 \div bps)}
Span(lo, hi) == [first |-> lo, limit |-> hi]  \* exclusive upper bound
LE(a, b) == a.mib < b.mib \/ (a.mib = b.mib /\ a.sector <= b.sector)
Within(r, w) ==
  /\ LE(w.first, r.first) /\ ~LE(r.limit, r.first) /\ LE(r.limit, w.limit)

VARIABLES sector, size, fault, reply, view, phase, verified, ctrl, cmd, dataRings, durable, ack
fixed == <<sector, size, fault, reply>>
writeState == <<cmd, dataRings, durable, ack>>
progress == <<phase, verified, ctrl, writeState>>
vars == <<fixed, view, progress>>

Scale == 4096 \div sector
PerMiB == 256 * Scale
Page(n) == Lba(n \div 256, (n % 256) * Scale)
Pages(first, count) == Span(Page(first), Page(first + count))
FromEnd(n) ==
  IF n <= size.sector THEN Lba(size.mib, size.sector - n)
  ELSE Lba(size.mib - 1, PerMiB + size.sector - n)

Table == (128 * 128) \div sector
Primary == Span(Lba(0, 0), Lba(0, 2 + Table))
Backup == Span(FromEnd(1 + Table), size)
Esp == Pages(256, 131072)
EarlyHeader == Pages(16, 1)
System == Pages(131328, 4297728)
DataFirst == 131328 + 4297728 + 1024
LogFirst == (size.mib - 1) * 256 - 8192
DataPages == LogFirst - DataFirst
Data == Pages(DataFirst, DataPages)
Log == Pages(LogFirst, 8192)
Header == Pages(LogFirst, 1)

Geometry ==
  /\ Scale * sector = 4096 /\ size.sector \in 0..(PerMiB - 1)
  /\ Primary.limit = Lba(0, IF sector = 512 THEN 34 ELSE 6)
  /\ LE(Primary.limit, EarlyHeader.first) /\ EarlyHeader.first.sector * sector = 65536
  /\ LE(EarlyHeader.limit, Esp.first)
  /\ Esp.first = Lba(1, 0) /\ Esp.limit = System.first
  /\ System.limit = Lba(17301, 0) /\ Data.first = Lba(17305, 0)
  /\ DataPages > 0 /\ Data.limit = Log.first /\ Log.first = Lba(size.mib - 33, 0)
  /\ Log.limit = Lba(size.mib - 1, 0) /\ LE(Log.limit, Backup.first)
  /\ Backup.limit = size /\ Backup.first.sector \in 0..(PerMiB - 1)
  /\ (size.mib - Backup.first.mib) * PerMiB + size.sector - Backup.first.sector
       = (IF sector = 512 THEN 33 ELSE 5)
  /\ FromEnd(1) = (IF size.sector = 0 THEN Lba(size.mib - 1, PerMiB - 1)
                   ELSE Lba(size.mib, size.sector - 1))

\* The fixed GPT GUIDs describe a layout. Pin the physical target instead.
\* A second handle on the selected controller is ambiguous even if its
\* namespace looks like a clone. An unrelated ESP on another path is safe.
Target == [bus |-> "NVMe", path |-> "J3", nsid |-> 1, media |-> "A",
           bps |-> sector, capacity |-> size]
Peer == [Target EXCEPT !.path = "J4", !.media = "B"]
Ufs == [Target EXCEPT !.bus = "UFS", !.path = "LUN0", !.nsid = 0]
Replacement == [Target EXCEPT !.media = "B"]
Changes == {"Removed", "Swapped", "Ambiguous", "OtherNS", "UFS", "SPI", "BadSector", "Short"}
\* Enumerate handle indices: two identical answers must not collapse into one.
Visible ==
  CASE view = "Removed" -> <<>>
    [] view = "Swapped" -> <<Replacement>>
    [] view = "Ambiguous" -> <<Target, Target>>
    [] view = "OtherNS" -> <<Target, [Target EXCEPT !.nsid = 2]>>
    [] view = "UFS" -> <<Ufs>>
    [] view = "SPI" -> <<[Target EXCEPT !.bus = "SPI"]>>
    [] view = "Dual" -> <<Peer, Target>>
    [] view = "WithUfs" -> <<Ufs, Target>>
    [] view = "BadSector" -> <<[Target EXCEPT !.bps = 2048]>>
    [] view = "Short" -> <<[Target EXCEPT !.capacity = FromEnd(1)]>>
    [] OTHER -> <<Target>>
Candidates == {i \in DOMAIN Visible : Visible[i].path = Target.path}
Device == Visible[CHOOSE i \in Candidates : TRUE]
Pinned == Cardinality(Candidates) = 1 /\ Device = Target

\* Archived J3 Q8BNVI01 install. StorageInstall covers Q8BINS02.
\* Program issues a write. Readback confirms synchronization and comparison.
\* Raw models the envelope of all non-header extents, including the last page.
Order == <<"System", "ClearEarly", "ClearLog", "Invalidate", "Raw", "NXSB", "ESP", "Backup", "Primary">>
InstallOps == {Order[i] : i \in DOMAIN Order}
Windows == [System |-> System, ClearEarly |-> EarlyHeader, ClearLog |-> Header, Invalidate |-> Pages(DataFirst, 1),
            Raw |-> Pages(DataFirst + 1, DataPages - 1), NXSB |-> Pages(DataFirst, 1),
            ESP |-> Esp, Backup |-> Backup, Primary |-> Primary]
Plan ==
  CASE fault = "RawOverrun" -> [Windows EXCEPT !.Raw.limit = Page(LogFirst + 1)]
    [] fault = "Guard" -> [Windows EXCEPT !.System.limit = Data.first]
    [] fault = "RoundedTail" -> [Windows EXCEPT !.Backup.limit = Lba(size.mib, 0)]
    [] OTHER -> Windows
ImagePages == IF fault = "BadImage" THEN DataPages - 1 ELSE DataPages
PlanOK ==
  /\ ImagePages = DataPages
  /\ \A op \in InstallOps : IF op = "Raw" THEN Within(Plan[op], Windows[op])
                             ELSE Plan[op] = Windows[op]
  /\ fault # "Lba32" \/ LE(size, Lba(2097152 * (sector \div 512), 0))

BadPlans == {"RawOverrun", "Guard", "BadImage", "WrongFingerprint", "WrongPlan"}
BadExisting == {"UpdateWrongGPT", "UpdateWrongNXSB", "UpdateWrongSystem"}
BeforeCommit == {"InstallDisconnected", "UpdateDisconnected", "UpdateInputsChanged"}
Updating == fault \in BadExisting \cup {"Update", "UpdateDisconnected", "UpdateInputsChanged", "UpdateReadback"}
Existing == InstallOps \ {"ESP"}
BootDenials == {"WrongESP", "UfsESP", "ExplicitUfs", "ConflictingSelectors", "PresetNsid"}
BootFaults == BootDenials \cup {"CutAfterBackup", "ExitFailed", "DisableTimeout",
               "UpstreamFailed", "DownstreamFailed", "BridgeLost",
               "IdentifyChanged", "MixedGPT", "BadNXSB", "WrongRoot", "WrongData", "TwoVolumes"}
GptChecks == [Data |-> "GptBeforeData", Log |-> "GptBeforeLog", QBH1 |-> "GptBeforeReceipt"]
GptFaults == {GptChecks[p] : p \in DOMAIN GptChecks}
IoFaults == {"Empty", "DataOverrun", "LogOverrun", "WrongHeader", "Timeout", "FlushFailed",
             "LostBefore", "LostWait", "LostData"}
            \cup GptFaults
\* One optional queue-0 command per test. A bad CQE or fatal CSTS can
\* accompany the same status as a benign unsupported feature.
AdminNext == [Thermal |-> "Mount", SMART |-> "Data"]
AdminOps == DOMAIN AdminNext
AdminStatus == [OK |-> 0, InvalidOpcode |-> 1, InvalidField |-> 2,
                InvalidLog |-> \h109, FixedFeature |-> \h10E,
                TransferError |-> 4, StraySuccess |-> 0, StrayUnsupported |-> 2, Fatal |-> 2]
NoCQE == {"Timeout", "ControllerLost"}
Replies == IF fault \in AdminOps THEN DOMAIN AdminStatus \cup NoCQE ELSE {"OK"}
AdminFailures == NoCQE \cup {"TransferError", "StraySuccess", "StrayUnsupported", "Fatal"}
\* Expected last step before PSCI, checked independently of the transition guards.
ResetFrom == [Panic |-> "Checkpoint", BusyBuffers |-> "Checkpoint",
              SyncFailed |-> "VolumeSync", PanicArmed |-> "Armed", CannotSleep |-> "Armed",
              GateTimeout |-> "DrainGate", FinalFlushFailed |-> "FinalFlush",
              DeleteSQFailed |-> "DeleteSQ", DeleteCQFailed |-> "DeleteCQ",
              BadCC |-> "CheckSHN", BadCSTS |-> "CheckSHN", BudgetExpired |-> "CheckSHN",
              SHSTLost |-> "WaitSHST", SHSTFatal |-> "WaitSHST", SHSTTimeout |-> "WaitSHST",
              Reboot |-> "ShutdownComplete"]
Reboots == DOMAIN ResetFrom
ShutdownPrev == [Checkpoint |-> "QBH1", VolumeSync |-> "Checkpoint", Armed |-> "VolumeSync",
                 DrainGate |-> "Armed", FinalFlush |-> "DrainGate", DeleteSQ |-> "FinalFlush",
                 DeleteCQ |-> "DeleteSQ", CheckSHN |-> "DeleteCQ", WaitSHST |-> "CheckSHN",
                 ShutdownComplete |-> "WaitSHST"]
BadReceipts == {"StaleReceipt", "ForeignReceipt", "OldLogOffset"}
Success == {"OK", "Dual", "WithUfs", "FirstPage", "Switch", "Update", "LegacyNvme"} \cup BadReceipts
Switched == fault \in {"Switch", "UpstreamFailed", "DownstreamFailed", "BridgeLost", "Race"}
Cases == Success \cup Changes \cup BadPlans \cup InstallOps \cup BootFaults \cup IoFaults \cup AdminOps
         \cup BadExisting \cup BeforeCommit \cup {"UpdateReadback"} \cup Reboots
         \cup {"Race"} \cup (IF size.sector # 0 THEN {"RoundedTail"} ELSE {})
         \cup (IF sector = 512 /\ size.mib > 2097152 THEN {"Lba32"} ELSE {})
Terminal == {"Rejected", "Resumed"}
Off == [efi |-> FALSE, queues |-> "None", bound |-> FALSE]
Firmware == [efi |-> TRUE, queues |-> "UEFI", bound |-> FALSE]
Native == [efi |-> FALSE, queues |-> "XNU", bound |-> TRUE]
Retired == [efi |-> FALSE, queues |-> "Retired", bound |-> FALSE]
Closed == [Off EXCEPT !.queues = "Closed"]  \* Admission closed, shutdown owns the remaining steps.
Command(op, disk, span, fua) == [op |-> op, disk |-> disk, span |-> span, fua |-> fua]
NoCommand == Command("None", Target, Span(Page(0), Page(0)), FALSE)
Synced == durable.op = "Data"

Init ==
  /\ sector \in {512, 4096} /\ size \in Sizes(sector) /\ fault \in Cases /\ reply \in Replies
  /\ view = IF fault \in Changes \cup {"Dual", "WithUfs"} THEN fault ELSE "Solo"
  /\ phase = "Preflight" /\ verified = {} /\ ctrl = Off
  /\ cmd = NoCommand /\ dataRings = 0 /\ durable = NoCommand /\ ack = "None"

Move(next) ==
  /\ phase' = next /\ UNCHANGED <<verified, ctrl, writeState>>
Reject == Move("Rejected")

Program ==
  /\ phase = "Program" /\ phase' = "Readback"
  /\ LET op == IF Updating THEN "ESP" ELSE Order[Cardinality(verified) + 1]
     IN cmd' = Command(op, Device, Plan[op], FALSE)
  /\ UNCHANGED <<verified, ctrl, dataRings, durable, ack>>

Readback ==
  /\ phase = "Readback"
  /\ IF fault = cmd.op \/ fault = "UpdateReadback" THEN Reject
     ELSE /\ verified' = verified \cup {cmd.op}
          /\ phase' = CASE cmd.op = "NXSB" -> "Confirm"
                        [] Updating \/ cmd.op = "Primary" \/ (cmd.op = "Backup" /\ fault = "CutAfterBackup") -> "PowerOn"
                        [] OTHER -> "Program"
          /\ UNCHANGED <<ctrl, writeState>>

\* A successful read-only update preflight establishes the installed layout
\* and all non-ESP prerequisites without issuing an installation write.
CheckExisting ==
  /\ phase = "Existing"
  /\ IF fault \in BadExisting THEN Reject
     ELSE /\ verified' = Existing /\ phase' = "Confirm"
          /\ UNCHANGED <<ctrl, writeState>>

\* Buffer and authenticate ESP (and fresh GPT). No more input is needed
\* once the sender has checked the sources again and confirmed this plan.
Confirm ==
  /\ phase = "Confirm"
  /\ IF fault \in BeforeCommit THEN Reject ELSE Move("Program")

\* A cut after writing only the backup reaches the same admission check.
\* On the next cold boot, the last command names the durable QBH1 block.
PowerOn ==
  /\ phase = "PowerOn" /\ phase' = "UEFI" /\ ctrl' = Firmware
  /\ UNCHANGED <<verified, writeState>>
EspParent ==
  CASE fault = "WrongESP" -> Peer
    [] fault = "UfsESP" -> Ufs
    [] OTHER -> Device
\* Project BOOT_ARGS.TXT onto the storage keys. Legacy NVMe images already
\* name their transport. Only firmware can supply the namespace to XNU.
StorageArgs ==
  CASE fault = "LegacyNvme" -> <<"q8b-nvme=1">>
    [] fault = "ExplicitUfs" -> <<"q8b-nvme=0">>
    [] fault = "ConflictingSelectors" -> <<"q8b-disk=auto", "q8b-nvme=1">>
    [] fault = "PresetNsid" -> <<"q8b-disk=auto", "q8b-nsid=1">>
    [] OTHER -> <<"q8b-disk=auto">>
NvmeSelected ==
  /\ StorageArgs \in {<<"q8b-disk=auto">>, <<"q8b-nvme=1">>}
  /\ EspParent.bus = "NVMe" /\ EspParent.nsid # 0
  /\ EspParent = Target
ReceiptDisk == IF fault = "ForeignReceipt" THEN Peer ELSE cmd.disk
ReceiptAttempt == IF fault = "StaleReceipt" THEN 1 ELSE 2
ReceiptPage == IF fault = "OldLogOffset" THEN 31237888 ELSE LogFirst
ReadReceipt ==
  IF cmd.op # "QBH1" THEN "None"
  ELSE IF ReceiptDisk = EspParent /\ cmd.span = Header /\ ReceiptAttempt = 2 /\ ReceiptPage = LogFirst
       THEN "Accepted" ELSE "Ignored"
Boot ==
  /\ phase = "UEFI"
  /\ IF {"Primary", "Backup"} \subseteq verified /\ NvmeSelected
     THEN /\ ack' = ReadReceipt /\ cmd' = Command("Counter", EspParent, Esp, FALSE)
          /\ phase' = "Exit" /\ UNCHANGED <<verified, ctrl, dataRings, durable>>
     ELSE Reject

\* ExitBootServices ends Block I/O. Old queues may still DMA until RDY=0.
Handoff(next, state) ==
  /\ phase' = next /\ ctrl' = state /\ UNCHANGED <<verified, writeState>>
Stop == Handoff("Stopped", Retired)

\* HCTM follows discovery. A bench SMART sample holds the request gate
\* before Data uses the shared DMA window. Race visits both boundaries.
Optional(op) == IF ack = "None" /\ fault \in {op, "Race"} THEN op ELSE AdminNext[op]
Admin ==
  /\ phase \in AdminOps /\ ctrl = Native
  /\ IF reply \in NoCQE THEN Stop
     ELSE LET \* Collapse the phase, CID, SQID and SQHD checks into one match.
              matched == reply \notin {"StraySuccess", "StrayUnsupported"}
              ready == reply # "Fatal"  \* RDY=1, CFS=0 on error
              status == AdminStatus[reply]
          IN IF matched /\ (status = 0 \/ (ready /\ status \in {1, 2, \h109, \h10E}))
             THEN Move(AdminNext[phase]) ELSE Stop

Identify == IF fault = "IdentifyChanged" THEN [Device EXCEPT !.nsid = 2] ELSE Device
Takeover ==
  \/ /\ phase = "Exit"
     /\ IF fault = "ExitFailed" THEN Reject ELSE Handoff("Disable", [ctrl EXCEPT !.efi = FALSE])
  \/ /\ phase = "Disable"
     /\ IF fault = "DisableTimeout" THEN Reject
        ELSE Handoff(IF Switched THEN "Upstream" ELSE "Start", Off)
  \* BME may have been cleared at EBS. Each bridge is checked with the
  \* controller stopped. Only successful readback admits the next hop.
  \/ /\ phase = "Upstream" /\ ctrl = Off
     /\ IF fault = "UpstreamFailed" THEN Reject ELSE Move("Downstream")
  \/ /\ phase = "Downstream" /\ ctrl = Off
     /\ IF fault \in {"DownstreamFailed", "BridgeLost"} THEN Reject ELSE Move("Start")
  \/ /\ phase = "Start" /\ ctrl = Off
     /\ Handoff("Identify", [ctrl EXCEPT !.queues = "XNU"])
  \/ /\ phase = "Identify"
     /\ IF Identify = cmd.disk /\ verified = InstallOps /\ fault # "MixedGPT"
        THEN Handoff(Optional("Thermal"), [ctrl EXCEPT !.bound = TRUE]) ELSE Reject

RootParent == IF fault = "WrongRoot" THEN Peer ELSE Device
\* Each candidate is a writable volume with the expected UUID. Follow
\* its physical parent back to the disk captured by the UEFI counter write.
Parents ==
  CASE fault = "TwoVolumes" -> <<Device, Device>>
    [] fault = "WrongData" -> <<Peer>>
    [] OTHER -> Visible
Volumes == {i \in DOMAIN Parents : Parents[i] = cmd.disk}
NXPages == IF fault = "BadNXSB" THEN DataPages + 1 ELSE DataPages
ExpectedData == IF fault = "FirstPage" THEN Pages(4430080, 1) ELSE Pages(LogFirst - 1, 1)
Recovered == IF fault = "LostData" THEN NoCommand ELSE durable
Mount ==
  /\ phase = "Mount" /\ ctrl = Native /\ cmd.op = "Counter"
  /\ IF RootParent = cmd.disk /\ Cardinality(Volumes) = 1 /\ NXPages = DataPages
     THEN Move(IF ack = "None" THEN Optional("SMART") ELSE "ReadData") ELSE Reject
ReadData ==
  /\ phase = "ReadData"
  /\ IF Recovered = Command("Data", Device, ExpectedData, TRUE) THEN Move("Resumed") ELSE Reject

\* Issue partition-relative 4 KiB requests. Validate the full request
\* before translating it. The independent monitor checks native LBAs.
Issue(first, count, offset, length, next) ==
  IF offset >= 0 /\ offset < count /\ length > 0 /\ length <= count - offset
  THEN /\ cmd' = Command(phase, Device, Pages(first + offset, length), TRUE)
       \* Count SQ doorbells even when a replay would leave cmd identical.
       /\ dataRings' = IF phase = "Data" THEN dataRings + 1 ELSE dataRings
       /\ phase' = next /\ UNCHANGED <<verified, ctrl, durable, ack>>
  ELSE Reject
RuntimeIO ==
  \/ /\ phase = "Data"
     /\ IF fault = "LostBefore" THEN Stop
        ELSE Issue(DataFirst, DataPages, IF fault = "FirstPage" THEN 0 ELSE DataPages - 1,
                   CASE fault = "Empty" -> 0 [] fault = "DataOverrun" -> 2 [] OTHER -> 1, "Drain")
  \/ /\ phase = "Drain"
     /\ IF fault \in {"LostWait", "Timeout"} THEN Stop ELSE Move("Flush")
  \/ /\ phase = "Flush"
     /\ IF fault = "FlushFailed" THEN Stop
        ELSE /\ durable' = cmd /\ phase' = "Log"
             /\ UNCHANGED <<verified, ctrl, cmd, dataRings, ack>>
  \/ /\ phase = "Log"
     /\ Issue(LogFirst, 8192, 8191, IF fault = "LogOverrun" THEN 2 ELSE 1, "QBH1")
  \/ /\ phase = "QBH1" /\ Synced
     /\ Issue(LogFirst, 1, IF fault = "WrongHeader" THEN 1 ELSE 0, 1,
              IF fault \in Reboots THEN "Checkpoint" ELSE "PowerOn")

\* PSCI proceeds even when shutdown fails. The resident checkpoint arms
\* once. Closing admission precedes waiting for the last request. Entering
\* WaitSHST represents the single CC.SHN write after CC/CSTS/deadline checks.
ShutdownStep(next, failures) == Move(IF fault \in failures THEN "PowerOn" ELSE next)
Shutdown ==
  /\ phase \in DOMAIN ShutdownPrev
  /\ CASE phase = "Checkpoint" -> ShutdownStep("VolumeSync", {"Panic", "BusyBuffers"})
       [] phase = "VolumeSync" -> ShutdownStep("Armed", {"SyncFailed"})
       [] phase = "Armed" -> IF fault \in {"PanicArmed", "CannotSleep"} THEN Move("PowerOn")
                             ELSE Handoff("DrainGate", Closed)
       [] phase = "DrainGate" -> ShutdownStep("FinalFlush", {"GateTimeout"})
       [] phase = "FinalFlush" -> ShutdownStep("DeleteSQ", {"FinalFlushFailed"})
       [] phase = "DeleteSQ" -> ShutdownStep("DeleteCQ", {"DeleteSQFailed"})
       [] phase = "DeleteCQ" -> ShutdownStep("CheckSHN", {"DeleteCQFailed"})
       [] phase = "CheckSHN" -> ShutdownStep("WaitSHST", {"BadCC", "BadCSTS", "BudgetExpired"})
       [] phase = "WaitSHST" -> ShutdownStep("ShutdownComplete", {"SHSTLost", "SHSTFatal", "SHSTTimeout"})
       [] phase = "ShutdownComplete" -> Move("PowerOn")

\* Recheck and write admission share a lock. A command that waited for a
\* failed check cannot use either previously published window this boot.
GptRevoked == phase \in DOMAIN GptChecks /\ fault = GptChecks[phase]
Runtime ==
  \* The next caller sees the retired controller even if the link recovers.
  IF ctrl = Retired THEN Reject
  ELSE /\ ctrl = Native
       /\ IF GptRevoked THEN Reject ELSE RuntimeIO

\* One topology change can interleave before any further command, including
\* between a write and its readback, and after XNU has mounted Data.
Change ==
  /\ fault = "Race" /\ view = "Solo" /\ phase # "Preflight"
  /\ view' \in Changes /\ UNCHANGED progress
Step ==
  \/ /\ phase = "Preflight"
     /\ IF PlanOK /\ fault \notin {"WrongFingerprint", "WrongPlan"}
           THEN Move(IF Updating THEN "Existing" ELSE "Program") ELSE Reject
  \/ CheckExisting \/ Confirm
  \/ Program \/ Readback \/ PowerOn \/ Boot \/ Takeover \/ Admin \/ Mount \/ ReadData \/ Runtime \/ Shutdown
Next ==
  /\ UNCHANGED fixed
  /\ IF phase \in Terminal THEN UNCHANGED <<view, progress>>
     ELSE Change \/ (UNCHANGED view /\ IF Pinned THEN Step ELSE Reject)

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
  /\ sector \in {512, 4096} /\ size \in Sizes(sector) /\ fault \in Cases /\ reply \in Replies
  /\ view \in Changes \cup {"Solo", "Dual", "WithUfs"}
  /\ phase \in Terminal \cup AdminOps \cup DOMAIN ShutdownPrev \cup
       {"Preflight", "Existing", "Confirm", "Program", "Readback", "PowerOn", "UEFI", "Exit", "Disable",
        "Upstream", "Downstream", "Start", "Identify", "Mount", "Data", "Drain", "Flush", "Log", "QBH1",
        "ReadData", "Stopped"}
  /\ verified \subseteq InstallOps /\ ctrl.queues \in {"None", "UEFI", "XNU", "Retired", "Closed"}
  /\ ctrl.efi \in BOOLEAN /\ ctrl.bound \in BOOLEAN /\ durable.op \in {"None", "Data"}
  /\ ack \in {"None", "Accepted", "Ignored"}

Publication ==
  /\ (phase = "Readback" => cmd.op \in InstallOps \ verified)
  /\ ("NXSB" \in verified => {"Invalidate", "Raw"} \subseteq verified)
  /\ ("Primary" \in verified /\ ~Updating => verified = InstallOps)
  /\ (Updating /\ cmd.op \in InstallOps => cmd.op = "ESP")
  /\ (fault \in BadExisting => cmd = NoCommand)
  /\ (fault \in BeforeCommit => cmd.op \notin {"ESP", "Backup", "Primary", "Counter"})
  /\ (phase = "Confirm" => "ESP" \notin verified /\ "NXSB" \in verified)
  /\ (fault \in Changes \cup BadPlans \cup {"RoundedTail", "Lba32"} => cmd = NoCommand)
  /\ (fault = "CutAfterBackup" => "Primary" \notin verified /\ cmd.op # "Counter")
  /\ (cmd.op \in InstallOps \ {"Raw"} => cmd.span = Windows[cmd.op])
  /\ (cmd.op = "ClearEarly" => "System" \in verified)
  /\ (cmd.op = "ClearLog" => "ClearEarly" \in verified)
  /\ (cmd.op = "Invalidate" => "ClearLog" \in verified)
  /\ (cmd.op = "Raw" => "Invalidate" \in verified /\ Within(cmd.span, Windows.Raw))
  /\ (cmd.op = "NXSB" => "Raw" \in verified)
  /\ (cmd.op = "ESP" => "NXSB" \in verified)
  /\ (cmd.op = "Backup" => "ESP" \in verified)
  /\ (cmd.op = "Primary" => "Backup" \in verified)

ControllerSafety ==
  /\ (ctrl.efi => ctrl = Firmware)
  /\ (ctrl.bound => ctrl = Native /\ verified = InstallOps)
  /\ (phase \in {"UEFI", "Exit"} => ctrl = Firmware)
  /\ (phase = "Disable" => ~ctrl.efi /\ ctrl.queues = "UEFI")
  /\ (phase \in {"Upstream", "Downstream", "Start"} => ctrl = Off)
  /\ (phase \in {"Upstream", "Downstream"} => Switched)
  /\ (phase = "Identify" => ~ctrl.efi /\ ctrl.queues = "XNU" /\ ~ctrl.bound)
  /\ (phase \in AdminOps => ctrl = Native /\ cmd.op = "Counter" /\ dataRings = 0)
  /\ (phase \in {"Mount", "Data", "Drain", "Flush", "Log", "QBH1", "ReadData", "Resumed"} => ctrl = Native)

BootDiskBinding ==
  /\ (fault \in BootDenials => cmd.op # "Counter" /\ ack = "None" /\ ctrl \in {Off, Firmware})
  /\ (cmd.op = "Counter" => cmd.disk = Target /\ cmd.disk.nsid # 0)
  /\ (ctrl.bound => cmd.disk = Target /\ fault \notin BootDenials \cup {"IdentifyChanged"})

ShutdownSafety ==
  /\ (phase \in DOMAIN ShutdownPrev =>
       /\ fault \in Reboots /\ cmd.op = "QBH1" /\ ack = "None"
       /\ durable = Command("Data", Target, ExpectedData, TRUE)
       /\ ctrl = (IF phase \in {"Checkpoint", "VolumeSync", "Armed"} THEN Native ELSE Closed))
  /\ (phase = "WaitSHST" => fault \in {"Reboot", "SHSTLost", "SHSTFatal", "SHSTTimeout"})
  /\ (phase = "ShutdownComplete" => fault = "Reboot")

\* Expected first failure, independent of submit's status-code checks.
StopPoint ==
  CASE reply \in AdminFailures -> fault
    [] fault = "LostBefore" -> "Data"
    [] fault \in {"LostWait", "Timeout"} -> "Drain"
    [] fault = "FlushFailed" -> "Flush"
    [] OTHER -> "None"
FirstError ==
  /\ dataRings \in 0..1
  /\ (cmd.op = "Data" \/ Synced => dataRings = 1)
  /\ (StopPoint # "None" =>
       /\ durable = NoCommand /\ ack = "None" /\ cmd.op \notin {"Log", "QBH1"}
       /\ (StopPoint \notin {"Drain", "Flush"} => dataRings = 0))
  /\ (phase = "Stopped" => ctrl = Retired)
  /\ (ctrl = Retired =>
       /\ StopPoint # "None" /\ phase \in {"Stopped", "Rejected"}
       /\ IF StopPoint \in {"Drain", "Flush"} THEN cmd.op = "Data" /\ dataRings = 1
          ELSE cmd.op = "Counter" /\ dataRings = 0)

WriteIsolation ==
  /\ cmd.disk.bus \notin {"UFS", "SPI"} /\ cmd.disk = Target
  /\ cmd.op \in InstallOps \cup {"None", "Counter", "Data", "Log", "QBH1"}
  /\ (cmd.op # "None" => Within(cmd.span, Span(Lba(0, 0), size)))
  /\ (cmd.op = "Counter" => Within(cmd.span, Esp))
  /\ (cmd.op \in {"Data", "Log", "QBH1"} => cmd.fua)
  /\ (cmd.op = "Data" => Within(cmd.span, Data) /\ cmd.span = ExpectedData)
  /\ (cmd.op = "Log" => Within(cmd.span, Log) /\ LE(Header.limit, cmd.span.first))
  /\ (cmd.op = "QBH1" => cmd.span = Header /\ Synced)

Persistence ==
  /\ (phase \in {"Drain", "Flush"} => cmd.op = "Data" /\ ~Synced)
  /\ (phase = "QBH1" => cmd.op = "Log" /\ Synced)
  /\ (ack # "None" => Synced /\ (ack = "Ignored") = (fault \in BadReceipts))
  /\ (phase = "Resumed" => Synced /\ ack # "None" /\ Recovered = durable /\ verified = InstallOps)

AccessOrder ==
  [][ /\ (cmd' # cmd =>
            /\ Pinned /\ cmd'.disk = Device
            /\ CASE cmd'.op \in InstallOps -> phase = "Program" /\ ctrl = Off
                 [] cmd'.op = "Counter" -> phase = "UEFI" /\ ctrl.efi /\ verified = InstallOps
                                            /\ cmd'.disk = EspParent /\ fault \notin BootDenials
                 [] OTHER -> phase = cmd'.op /\ ctrl = Native /\ RootParent = Target)
      /\ (verified' # verified => Pinned /\
           IF phase = "Existing" THEN Updating /\ verified' = Existing /\ fault \notin BadExisting
           ELSE phase = "Readback" /\ fault # cmd.op /\ verified' = verified \cup {cmd.op})
      /\ (phase = "Confirm" /\ phase' = "Program" => fault \notin BeforeCommit)
      /\ (phase' # phase /\ phase' = "Disable" => phase = "Exit" /\ fault # "ExitFailed")
      /\ (phase' # phase /\ phase' = "Upstream" => phase = "Disable" /\ fault # "DisableTimeout")
      /\ (phase' # phase /\ phase' = "Downstream" => phase = "Upstream" /\ fault # "UpstreamFailed")
      /\ (phase' # phase /\ phase' = "Start" =>
            IF Switched THEN phase = "Downstream" /\ fault \notin {"DownstreamFailed", "BridgeLost"}
            ELSE phase = "Disable" /\ fault # "DisableTimeout")
      /\ (ctrl'.queues = "XNU" /\ ctrl.queues # "XNU" => phase = "Start" /\ ctrl = Off)
      /\ (ctrl'.bound /\ ~ctrl.bound =>
           phase = "Identify" /\ cmd.op = "Counter" /\ Identify = cmd.disk /\ Identify = Target /\ Pinned)
      /\ (phase' # phase /\ phase' = "Thermal" => phase = "Identify")
      /\ (phase' # phase /\ phase' = "SMART" => phase = "Mount")
      /\ (phase \in AdminOps =>
            /\ UNCHANGED writeState
            /\ (Pinned /\ phase' # phase /\ reply \notin AdminFailures => phase' = AdminNext[phase]))
      /\ (dataRings' # dataRings => phase = "Data" /\ phase' = "Drain" /\ dataRings' = dataRings + 1)
      /\ (phase = StopPoint => phase' = "Stopped")
      /\ (ctrl' = Retired => UNCHANGED <<verified, writeState>>)
      /\ (ctrl = Retired => ctrl' = Retired)
      /\ (phase' \in DOMAIN ShutdownPrev => phase = ShutdownPrev[phase'])
      /\ (phase \in DOMAIN ShutdownPrev =>
            /\ UNCHANGED <<verified, writeState>>
            /\ IF phase = ResetFrom[fault] THEN phase' = "PowerOn" /\ ctrl' = ctrl
               ELSE phase' \in DOMAIN ShutdownPrev)
      /\ (durable' # durable => phase = "Flush" /\ ctrl = Native /\ Pinned /\ durable' = cmd)
      /\ (view \in Changes => UNCHANGED <<verified, ctrl, writeState>>)
      /\ (GptRevoked => UNCHANGED writeState)
    ]_vars

RaceCoverage ==
  fault = "Race" /\ view = "Solo" /\ phase \notin Terminal \cup {"Preflight"} =>
    \A v \in Changes : ENABLED (Next /\ view' = v)
Expected ==
  IF fault \in Success \cup Reboots \/ (fault \in AdminOps /\ reply \notin AdminFailures)
     \/ (fault = "Race" /\ view = "Solo")
  THEN "Resumed" ELSE "Rejected"
Resolves ==
  /\ (phase = "Preflight") ~> (phase = Expected)
  /\ (phase = "Preflight" /\ fault \in InstallOps) ~> (phase = "Readback" /\ cmd.op = fault)
  /\ (phase = "Preflight" /\ fault = "CutAfterBackup") ~> (phase = "UEFI" /\ "Backup" \in verified)
  /\ (phase = "Preflight" /\ fault \in BootDenials) ~> (phase = "UEFI" /\ verified = InstallOps)
  /\ (phase = "Preflight" /\ fault \in BeforeCommit) ~> (phase = "Confirm")
  /\ (phase = "Preflight" /\ fault = "UpdateReadback") ~> (phase = "Readback" /\ cmd.op = "ESP")
  /\ (phase = "Preflight" /\ fault \in AdminOps) ~> (phase = fault)
  /\ (phase = "Preflight" /\ StopPoint # "None") ~> (phase = StopPoint)
  /\ (phase = "Preflight" /\ fault \in IoFaults) ~> (phase = "Data")
  /\ \A p \in DOMAIN GptChecks : (phase = "Preflight" /\ fault = GptChecks[p]) ~> (phase = p)
  /\ (phase = "Preflight" /\ fault = "LostData") ~> (phase = "ReadData" /\ ack = "Accepted")
  /\ (phase = "Preflight" /\ fault \in Reboots) ~> (fault \in Reboots /\ phase = ResetFrom[fault])
  /\ (view \in Changes) ~> (phase = "Rejected")

=============================================================================
