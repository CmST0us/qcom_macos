-------------------------- MODULE RecoveryInstall --------------------------
EXTENDS Naturals, FiniteSets

\* External Recovery owns the installer, including on a disk with no GPT.
\* One operation, one injected fault and at most one explicitly approved
\* restart. "media" contains whole matching extents, not a progress journal.
\* A cut in flight may leave that extent matching or unusable. Digest, APFS
\* and flush results are observations, not a filesystem or controller model.
CONSTANTS UfsPages, J3Sectors512, SystemPages, SegmentPages, DataFirst, LogPages

VARIABLES mode, target, scenario, phase, tx, media, issued, cmd, retried

Disk(bus, path, unit, bps, count) ==
  [bus |-> bus, path |-> path, unit |-> unit, bps |-> bps, count |-> count,
   serial |-> "A", controllerVerified |-> TRUE]
Targets == {Disk("UFS", "UFSHC", 0, 4096, UfsPages),
            Disk("UFS", "UFSHC", 0, 4096, UfsPages + 269),
            Disk("NVMe", "J3", 1, 512, J3Sectors512),
            Disk("NVMe", "J3", 1, 4096, J3Sectors512 \div 8)}

Segments == {"Head", "Body", "Tail"}
DataOps == {"Newfs", "Template"}
Tables == {"Backup", "Primary"}
Publish == {"EFI"} \cup Tables
Items == Segments \cup DataOps \cup Publish
Modes == {"Install", "Check", "Repair"}
Terminal == {"Done", "Checked", "Rejected", "Recovery", "Cancelled"}
Changes == {"Missing", "Duplicate", "ChangedUnit", "Swap", "Unproved", "SPI",
            "ExternalUSB", "Resize", "SectorChange"}
BadDisk == {"BadGPT", "BadNXSB", "WrongSystem", "OrphanData"}
RetryFaults == {"Retry", "RetrySwap", "RetryVersion", "RetryCancel", "LostPrefix"}
VolumeFaults == {"ShortNXSB", "BadCheckpoint", "BadTemplate", "PresetAccount", "CloseFail"}
WindowFaults == {"WrongTools", "ShortWindow", "WindowSwap", "WindowBusy", "NoGrant"}
Cases ==
  ({"OK", "NoSelection", "Cancel", "BadManifest"} \X {"Menu"})
  \cup (Changes \X {"Probe"})
  \cup ((BadDisk \cup IF mode = "Install" THEN {"Installed"} ELSE {"Blank"}) \X {"Preview"})
  \cup IF mode = "Check" THEN {<<"BadEFI", "Preview">>} ELSE
      LET steps == IF mode = "Repair" THEN {"EFI"} ELSE Items
      IN ((Changes \cup {"MediaGPT", "Version", "FlushFail", "ReadFail", "Cut"}) \X steps)
         \cup ({"FinalGPT", "FinalNXSB", "FinalSystem", "BootMismatch"} \X {"Review"})
         \cup IF mode = "Repair" THEN {<<"MediaNXSB", "EFI">>} ELSE
             ({"Digest", "Truncated", "Retry", "RetryReadback"} \X Segments)
             \cup (RetryFaults \X {"Tail"})
             \cup ({"Underflow", "Overrun", "ZeroLength"} \X DataOps)
             \cup (WindowFaults \X {"Window"})
             \cup ((VolumeFaults \cup {"UnmountFail", "FsckFail", "MountFail",
                                       "RetryBeforeEFI", "CutAfterBackup"}) \X {"Data"})

fixed == <<mode, target, scenario>>
state == <<phase, tx, media, issued, cmd, retried>>
vars == <<fixed, state>>
fault == scenario[1]
site == scenario[2]
step == tx.item
AtFault == site = step /\ ~retried
Restarting == fault \in RetryFaults \cup {"RetryBeforeEFI", "RetryReadback"}

\* Plan spans are half-open, in native sectors. The middle segment stands
\* for all intervening full chunks. Only the partition area rounds down.
Scale == 4096 \div target.bps
LogFirst == (target.count \div (256 * Scale) - 1) * 256 - LogPages
Pages == LogFirst - DataFirst
Span(lo, hi) == [first |-> lo, limit |-> hi]
Blocks(lo, hi) == Span(lo * Scale, hi * Scale)
Within(r, w) == w.first <= r.first /\ r.first < r.limit /\ r.limit <= w.limit
SystemFirst == 131328
SystemEnd == SystemFirst + SystemPages
TailFirst == SystemEnd - (SystemPages % SegmentPages)
Data == Blocks(DataFirst, LogFirst)
TableSectors == 16384 \div target.bps
Plan == [Head |-> Blocks(SystemFirst, SystemFirst + SegmentPages),
         Body |-> Blocks(SystemFirst + SegmentPages, TailFirst),
         Tail |-> Blocks(TailFirst, SystemEnd),
         Newfs |-> Data, Template |-> Data, EFI |-> Blocks(256, SystemFirst),
         Backup |-> Span(target.count - 1 - TableSectors, target.count),
         Primary |-> Span(0, 2 + TableSectors)]
Request ==
  CASE AtFault /\ fault = "Underflow" -> Span(Data.first - 1, Data.first)
    [] AtFault /\ fault = "Overrun" -> Span(Data.limit - Scale, Data.limit + 1)
    [] AtFault /\ fault = "ZeroLength" -> Span(Data.first, Data.first)
    [] step = "Template" -> Blocks(LogFirst - 1, LogFirst)
    [] OTHER -> Plan[step]

\* Handle positions change between preview and execution. Count indices so
\* two handles for a single controller cannot collapse into a single value.
Peer == [target EXCEPT !.path = "Other", !.serial = "B"]
Replacement == [target EXCEPT !.serial = "B"]
Changed(view) ==
  CASE view = "ChangedUnit" -> [target EXCEPT !.unit = @ + 1]
    [] view = "Unproved" -> [target EXCEPT !.controllerVerified = FALSE]
    [] view = "Swap" -> Replacement
    [] view = "SPI" -> [target EXCEPT !.bus = "SPI"]
    [] view = "ExternalUSB" -> [target EXCEPT !.bus = "USB"]
    [] view = "Resize" -> [target EXCEPT !.count = @ - 1]
    [] view = "SectorChange" -> [target EXCEPT !.bps = 2048]
    [] OTHER -> target
Handles(view) ==
  CASE view = "Duplicate" -> <<target, target, Peer>>
    [] view = "Missing" -> <<Peer>>
    [] view = "Preview" -> <<Peer, target>>
    [] OTHER -> <<Changed(view), Peer>>
Candidates(v) == {i \in DOMAIN Handles(v) : Handles(v)[i].path = target.path}
Unique(v) == Cardinality(Candidates(v)) = 1
Device(v) == IF Unique(v) THEN Handles(v)[CHOOSE i \in Candidates(v) : TRUE] ELSE Peer
ProbeView == CASE retried /\ fault = "RetrySwap" -> "Swap"
               [] site = "Probe" -> fault
               [] OTHER -> "Preview"
LiveView == IF AtFault /\ fault \in Changes THEN fault ELSE "Reordered"
Identified(d) ==
  /\ d.controllerVerified
  /\ \/ /\ d.bus = "UFS" /\ d.path = "UFSHC" /\ d.unit = 0 /\ d.bps = 4096
     \/ /\ d.bus = "NVMe" /\ d.path = "J3" /\ d.unit = 1 /\ d.bps \in {512, 4096}

\* An absent GPT is insufficient evidence of a new disk. Only a known
\* interrupted first install can be resumed on the original blank target.
InitialMedia ==
  CASE fault = "Blank" \/ (mode = "Install" /\ site # "Preview") -> {}
    [] fault = "OrphanData" -> DataOps
    [] fault = "BadGPT" -> Segments \cup DataOps \cup {"Backup"}
    [] fault = "WrongSystem" -> Tables \cup DataOps \cup {"Head", "Tail"}
    [] mode = "Repair" \/ fault = "BadEFI" -> Tables \cup DataOps \cup Segments
    [] OTHER -> Items
Blank == InitialMedia = {}
InstalledNX == IF fault = "BadNXSB" THEN "Damaged" ELSE "UserVolume"
ExistingOK == Tables \cup DataOps \subseteq media /\ InstalledNX = "UserVolume"
FreshTx == [item |-> "Head", selected |-> FALSE, approved |-> FALSE, bound |-> Peer,
            verified |-> {}, reused |-> {}, decoded |-> FALSE, window |-> FALSE,
            dataReady |-> FALSE]
Init ==
  /\ mode \in Modes /\ target \in Targets /\ scenario \in Cases
  /\ phase = "External" /\ tx = FreshTx /\ media = InitialMedia
  /\ issued = {} /\ cmd = [disk |-> Peer, span |-> Span(0, 0)] /\ retried = FALSE

Move(next) == phase' = next /\ UNCHANGED <<tx, media, issued, cmd, retried>>
Update(next, record) ==
  /\ phase' = next /\ tx' = record /\ UNCHANGED <<media, issued, cmd, retried>>
Stop(reason) == Update(reason, [tx EXCEPT !.window = FALSE, !.approved = FALSE])
Reject == Stop("Rejected")

Probe ==
  /\ phase = "External"
  /\ IF Unique(ProbeView) /\ Identified(Device(ProbeView)) /\ Device(ProbeView) = target
     THEN Move("Menu") ELSE Reject

Select ==
  /\ phase = "Menu"
  /\ IF fault = "NoSelection" THEN Stop("Cancelled")
     ELSE Update("Preview", [tx EXCEPT !.selected = TRUE, !.bound = Device(ProbeView)])

Preview ==
  /\ phase = "Preview"
  /\ CASE fault = "Cancel" \/ (retried /\ fault = "RetryCancel") -> Stop("Cancelled")
       [] fault = "BadManifest" -> Reject
       [] mode = "Check" -> Move("Inspect")
       [] (mode = "Install" /\ ~Blank) \/ (mode = "Repair" /\ ~ExistingOK) -> Reject
       [] retried /\ fault = "RetryVersion" -> Reject
       [] OTHER -> Update("Compare", [tx EXCEPT !.approved = TRUE])

Inspect ==
  /\ phase = "Inspect"
  /\ IF ExistingOK /\ media = Items THEN Move("Checked") ELSE Move("Recovery")

NextPiece == [Head |-> "Body", Body |-> "Tail", Tail |-> "Newfs"]
AdvancePiece(proof) ==
  LET next == IF step = "Tail" /\ mode = "Repair" THEN "EFI" ELSE NextPiece[step]
      where == CASE next = "EFI" -> "Issue"
                 [] next \in Segments -> "Compare"
                 [] DataOps \subseteq media -> "Checkpoint"
                 [] OTHER -> "Window"
  IN Update(where, [proof EXCEPT !.item = next, !.decoded = FALSE])

\* Compare against the manifest each time, even after reconnect. Only a
\* verified source may replace a mismatching segment on a first install.
Compare ==
  /\ phase = "Compare"
  /\ IF step \in media
     THEN AdvancePiece([tx EXCEPT !.verified = @ \cup {step}, !.reused = @ \cup {step}])
     ELSE IF mode = "Install" THEN Move("Decode") ELSE Reject
Decode ==
  /\ phase = "Decode"
  /\ IF AtFault /\ fault \in {"Digest", "Truncated"} THEN Reject
     ELSE Update("Issue", [tx EXCEPT !.decoded = TRUE])

Grant ==
  /\ phase = "Window"
  /\ LET offered == IF fault = "ShortWindow" THEN [Data EXCEPT !.limit = @ - Scale] ELSE Data
         owner == IF fault = "WindowSwap" THEN Replacement ELSE target
     IN IF mode = "Install" /\ Blank /\ tx.approved /\ offered = Data /\ owner = tx.bound /\
           fault \notin {"WindowBusy", "NoGrant", "WrongTools"}
        THEN Update("Issue", [tx EXCEPT !.window = TRUE]) ELSE Reject

LiveGPT == IF AtFault /\ fault = "MediaGPT" THEN {"Foreign"} ELSE media \cap Tables
LiveNX == IF AtFault /\ fault = "MediaNXSB" THEN "OtherVolume" ELSE InstalledNX
Bound ==
  /\ Unique(LiveView) /\ Device(LiveView) = tx.bound
  /\ LiveGPT = (IF mode = "Repair" THEN Tables ELSE tx.verified \cap Tables)
  /\ mode # "Repair" \/ LiveNX = InstalledNX
  /\ ~(AtFault /\ fault = "Version")
Permitted ==
  /\ tx.approved /\ Bound
  /\ IF mode = "Repair" THEN step = "EFI" ELSE mode = "Install"
  /\ IF step \in DataOps THEN tx.window /\ Within(Request, Data) ELSE Request = Plan[step]

Issue ==
  /\ phase = "Issue"
  /\ CASE step = "EFI" /\ fault = "RetryBeforeEFI" /\ ~retried -> Stop("Interrupted")
       [] step = "Primary" /\ fault = "CutAfterBackup" -> Stop("Recovery")
       [] ~Permitted -> Reject
       [] OTHER -> /\ phase' = "Flush" /\ issued' = issued \cup {step}
                   /\ cmd' = [disk |-> Device(LiveView), span |-> Request]
                   /\ UNCHANGED <<tx, media, retried>>

Flush ==
  /\ phase = "Flush"
  /\ UNCHANGED <<cmd, issued, retried>>
  /\ IF AtFault /\ fault \in RetryFaults \cup {"Cut", "FlushFail"}
     THEN /\ phase' = CASE fault = "Cut" -> "Recovery"
                        [] fault = "FlushFail" -> "Rejected"
                        [] OTHER -> "Interrupted"
          /\ tx' = [tx EXCEPT !.approved = FALSE, !.window = FALSE]
          /\ media' \in {media, media \cup {step}}
     ELSE /\ phase' = "Readback" /\ media' = media \cup {step} /\ UNCHANGED tx

Readback ==
  /\ phase = "Readback"
  /\ LET proof == [tx EXCEPT !.verified = @ \cup {step}]
     IN CASE AtFault /\ fault = "RetryReadback" -> Stop("Interrupted")
          [] step \notin media \/ (AtFault /\ fault = "ReadFail") -> Reject
          [] step \in Segments -> AdvancePiece(proof)
          [] step = "Newfs" -> Update("Issue", [proof EXCEPT !.item = "Template"])
          [] step = "Template" -> Update("Unmount", proof)
          [] step = "EFI" /\ mode = "Install" -> Update("Issue", [proof EXCEPT !.item = "Backup"])
          [] step = "Backup" -> Update("Issue", [proof EXCEPT !.item = "Primary"])
          [] OTHER -> Update("Review", proof)

\* Revoke write access, check the exact NXSB and checkpoint offline, then
\* fsck -n and verify the clean template on a fresh read-only mount.
ObservedPages == IF fault = "ShortNXSB" THEN Pages - 1 ELSE Pages
ValidCheckpoint == DataOps \subseteq media /\ ObservedPages = Pages /\ fault # "BadCheckpoint"
CleanTemplate == fault # "BadTemplate" /\ fault # "PresetAccount"
CheckVolume ==
  \/ /\ phase = "Unmount"
     /\ IF fault = "UnmountFail" THEN Reject ELSE Update("Checkpoint", [tx EXCEPT !.window = FALSE])
  \/ /\ phase = "Checkpoint"
     /\ IF ValidCheckpoint THEN Move("Fsck") ELSE Reject
  \/ /\ phase = "Fsck"
     /\ IF fault = "FsckFail" THEN Reject ELSE Move("RemountRO")
  \/ /\ phase = "RemountRO"
     /\ IF fault = "MountFail" THEN Reject ELSE Move("Validate")
  \/ /\ phase = "Validate"
     /\ IF CleanTemplate THEN Move("CloseRO") ELSE Reject
  \/ /\ phase = "CloseRO"
     /\ IF fault = "CloseFail" THEN Reject
        ELSE Update("Issue", [tx EXCEPT !.item = "EFI", !.dataReady = TRUE])

\* Re-probe the boot parent and compare both tables, System and the
\* original (repair) or newly validated (install) APFS identity.
ExpectedNX == IF mode = "Repair" THEN InstalledNX ELSE "NewVolume"
Review ==
  /\ phase = "Review"
  /\ LET parent == IF fault = "BootMismatch" THEN Peer ELSE target
         nx == IF fault = "FinalNXSB" THEN "OtherVolume" ELSE ExpectedNX
         observed == CASE fault = "FinalGPT" -> media \ {"Backup"}
                       [] fault = "FinalSystem" -> media \ {"Body"}
                       [] OTHER -> media
     IN IF observed = Items /\ parent = tx.bound /\ nx = ExpectedNX THEN Stop("Done") ELSE Reject

Restart ==
  /\ phase = "Interrupted"
  /\ phase' = "External" /\ tx' = FreshTx /\ retried' = TRUE
  /\ media' = IF fault = "LostPrefix" THEN media \ {"Head"} ELSE media
  /\ UNCHANGED <<issued, cmd>>

Next ==
  /\ UNCHANGED fixed
  /\ \/ Probe \/ Select \/ Preview \/ Inspect \/ Compare \/ Decode \/ Grant
     \/ Issue \/ Flush \/ Readback \/ CheckVolume \/ Review \/ Restart
     \/ /\ phase \in Terminal /\ UNCHANGED state
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
  /\ phase \in Terminal \cup {"External", "Menu", "Preview", "Inspect", "Compare",
       "Decode", "Window", "Issue", "Flush", "Readback", "Unmount", "Checkpoint",
       "Fsck", "RemountRO", "Validate", "CloseRO", "Review", "Interrupted"}
  /\ step \in Items /\ issued \subseteq Items /\ media \subseteq Items
  /\ tx.verified \subseteq Items /\ tx.reused \subseteq Segments /\ retried \in BOOLEAN

Geometry ==
  /\ Scale * target.bps = 4096 /\ SystemEnd + 1024 = DataFirst
  /\ Plan.Head.limit = Plan.Body.first /\ Plan.Body.first < Plan.Body.limit
  /\ Plan.Body.limit = Plan.Tail.first /\ Plan.Tail.limit = SystemEnd * Scale
  /\ 0 < SystemPages % SegmentPages /\ Plan.EFI.limit = Plan.Head.first
  /\ Data.limit - Data.first = Pages * Scale /\ Pages > 0
  /\ Plan.Primary.limit <= Plan.EFI.first /\ Plan.Backup.limit = target.count
  /\ (LogFirst + LogPages) * Scale <= Plan.Backup.first
  /\ Pages = CASE target.bus = "NVMe" -> 120588288
               [] target.count = UfsPages -> 26807808
               [] OTHER -> 26808064
  /\ LET tail == target.count - (LogFirst + LogPages) * Scale
     IN 256 * Scale <= tail /\ tail < 512 * Scale

UserConsent ==
  /\ (tx.approved => tx.selected /\ tx.bound = target /\ mode \in {"Install", "Repair"})
  /\ (phase = "Flush" => tx.selected /\ tx.approved /\ fault \notin {"NoSelection", "Cancel"})
  /\ (mode = "Check" \/ site = "Probe" \/ fault \in {"NoSelection", "Cancel"} =>
        issued = {} /\ media = InitialMedia /\ ~tx.window)
  /\ (retried /\ fault \in {"RetrySwap", "RetryVersion", "RetryCancel"} => ~tx.approved)

TargetIsolation ==
  phase = "Flush" =>
    /\ cmd.disk = target /\ cmd.disk.bus \in {"UFS", "NVMe"}
    /\ (cmd.disk.bus = "UFS" => cmd.disk.unit = 0)
    /\ cmd.disk.controllerVerified /\ cmd.disk # Peer
    /\ ~(AtFault /\ fault \in Changes \cup {"MediaGPT", "MediaNXSB", "Version"})
    /\ (mode = "Install" /\ step \notin DataOps => cmd.span = Plan[step])

ExistingData ==
  /\ (~Blank => issued \subseteq {"EFI"} /\ media \ {"EFI"} = InitialMedia \ {"EFI"})
  /\ (mode = "Repair" => ~tx.window /\ issued \subseteq {"EFI"})
  /\ (mode = "Repair" /\ issued # {} =>
        /\ ExistingOK /\ Segments \subseteq tx.verified /\ tx.reused = Segments
        /\ (phase = "Flush" => cmd.span = Plan.EFI)
        /\ media \ {"EFI"} = InitialMedia)
  /\ (mode = "Install" /\ ~Blank => issued = {} /\ ~tx.window)

WindowSafety ==
  /\ (tx.window => mode = "Install" /\ Blank /\ tx.approved /\ fault \notin WindowFaults
                  /\ Segments \subseteq tx.verified
                  /\ phase \in {"Issue", "Flush", "Readback", "Unmount"} /\ step \in DataOps)
  /\ (phase = "Flush" /\ step \in DataOps =>
        /\ tx.window /\ Data.first <= cmd.span.first /\ cmd.span.first < cmd.span.limit
        /\ cmd.span.limit <= LogFirst * Scale
        /\ (step = "Template" => "Newfs" \in tx.verified))
  /\ (tx.dataReady => ~tx.window /\ DataOps \subseteq media /\ ObservedPages = Pages
        /\ fault \notin VolumeFaults \cup {"WrongTools", "MountFail", "UnmountFail", "FsckFail"})

SegmentSafety ==
  /\ tx.verified \cap Segments \subseteq media
  /\ tx.reused \subseteq tx.verified
  /\ ("Body" \in tx.verified => "Head" \in tx.verified)
  /\ ("Tail" \in tx.verified => "Body" \in tx.verified)
  /\ (phase = "Flush" /\ step \in Segments =>
        /\ mode = "Install" /\ tx.decoded /\ step \notin media
        /\ ~(AtFault /\ fault \in {"Digest", "Truncated"}))
  /\ (phase = "Flush" /\ step \notin Segments => Segments \subseteq tx.verified)

Publication ==
  /\ tx.verified \subseteq media
  /\ (phase = "Flush" /\ step \in Publish =>
        /\ ~tx.window /\ Segments \subseteq media
        /\ IF mode = "Install" THEN tx.dataReady ELSE ExistingOK)
  /\ (mode = "Install" =>
        /\ ("Backup" \in issued => "EFI" \in tx.verified)
        /\ ("Primary" \in issued => {"Backup", "EFI"} \subseteq tx.verified))
  /\ (phase = "Review" => Publish \subseteq media /\ "EFI" \in tx.verified
        /\ (mode = "Install" => Tables \subseteq tx.verified))

Acceptance ==
  /\ (phase \in Terminal => ~tx.window /\ ~tx.approved)
  /\ (phase = "Done" =>
        /\ media = Items /\ issued # {} /\ "EFI" \in tx.verified
        /\ fault \notin {"FinalGPT", "FinalNXSB", "FinalSystem", "BootMismatch"}
        /\ IF mode = "Repair" THEN issued = {"EFI"}
           ELSE issued = Items /\ tx.dataReady /\ Tables \subseteq tx.verified)
  /\ (phase = "Checked" => mode = "Check" /\ ExistingOK /\ media = Items)

WriteOrder ==
  [][ /\ (phase' = "Flush" => phase = "Issue" /\ tx'.item = step)
      /\ (issued' # issued => phase' = "Flush" /\ issued' = issued \cup {step})
      /\ (media' # media => phase \in {"Flush", "Interrupted"})
      /\ (phase' = "Readback" => phase = "Flush" /\ step \in media')
      /\ (tx'.verified \ tx.verified # {} =>
            /\ tx'.verified \ tx.verified = {step}
            /\ step \in media
            /\ ((phase = "Compare" /\ step \in Segments) \/
                (phase = "Readback" /\ ~(AtFault /\ fault \in {"ReadFail", "RetryReadback"}))))
      /\ (phase' = "Fsck" => phase = "Checkpoint" /\ ~tx.window)
      /\ (phase' = "RemountRO" => phase = "Fsck" /\ ~tx.window)
      /\ (phase' = "Validate" => phase = "RemountRO" /\ ~tx.window)
      /\ (phase' = "CloseRO" => phase = "Validate")
      /\ (tx'.dataReady /\ ~tx.dataReady => phase = "CloseRO")
      /\ (phase' = "Done" => phase = "Review")
    ]_vars

RetryOrder ==
  [][ /\ (phase = "Interrupted" =>
            /\ ~retried /\ retried' /\ phase' = "External" /\ tx' = FreshTx
            /\ UNCHANGED <<issued, cmd>>)
      /\ (phase = "Compare" /\ step \in media => step \in tx'.reused)
      /\ (retried /\ phase = "Flush" /\ step \in Segments => step \notin media)
      /\ (retried /\ fault = "RetryBeforeEFI" /\ phase = "Flush" => step \in Publish)
    ]_vars

\* Independent outcomes prevent a read-only or reject-everything model
\* from satisfying the write restrictions vacuously.
Expected ==
  CASE fault \in {"Cancel", "NoSelection", "RetryCancel"} -> "Cancelled"
    [] fault \in {"Cut", "CutAfterBackup"} -> "Recovery"
    [] mode = "Check" /\ site = "Preview" -> "Recovery"
    [] mode = "Check" /\ fault = "OK" -> "Checked"
    [] fault \in {"OK", "Retry", "LostPrefix", "RetryBeforeEFI", "RetryReadback"} -> "Done"
    [] OTHER -> "Rejected"

Resolves ==
  /\ <>(phase = Expected)
  /\ (Restarting => <>(phase = "Interrupted") /\ <>retried)
  /\ (fault = "LostPrefix" => <>(retried /\ phase = "Flush" /\ step = "Head"))
  /\ (fault \in VolumeFaults => <>(phase = "Checkpoint"))
  /\ (fault \in {"BadTemplate", "PresetAccount", "CloseFail"} => <>(phase = "Validate"))
  /\ (fault \in WindowFaults => <>(phase = "Window"))
  /\ (fault = "CutAfterBackup" => <>(phase = "Recovery" /\ "Backup" \in media /\ "Primary" \notin media))
  /\ (fault \in {"ReadFail", "FlushFail", "Cut"} => <>(phase = "Flush" /\ step = site))
  /\ (site \in Items /\ fault \in Changes => <>(phase = "Issue" /\ step = site))
=============================================================================
