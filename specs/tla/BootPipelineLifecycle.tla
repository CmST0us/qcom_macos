------------------------ MODULE BootPipelineLifecycle ------------------------
EXTENDS Naturals, FiniteSets, Sequences

MaxIntid == 992   \* SC8280XP GICD_TYPER=0x7b041e (ITLines=30, 960 SPIs)

Layouts == {"Standalone", "DualBootDev"}
BuildEnvs == {"Docker", "Host"}
AutoChecks == {"AutoCheck", "UsbFallback"}
OsStates == {"Installer", "Ubuntu", "UEFI", "AutoRecorded", "Fastboot", "Crashdump900E",
             "MacRunning", "MacPanicked", "MacHung"} \cup AutoChecks
IpiModes == {"SingleCore", "NativeSGI"}

\* A key matches only when it occurs once with the exact value. The other
\* profiles, including one-shot trials, keep their own packing rules.
FixedWindowArgs == {"vm_compressor=2", "vm_compression_limit=294912",
                    "vm_max_num_swap_files=1", "kern.compressor_pool_multiplier=3"}
NativeArgs == {"q8b-apfs=1", "data-persist=2", "log-reserve=32", "data-fua=1", "q8b-disk=auto"}
UnsafeInputs == {"scratch-data.img", "RAMDisk", "PackedRAMDisk", "SeedAndMap",
                 "seed_identity", "data_uuid", "data_volume_uuid", "data_sha256",
                 "data-init-empty", "data-reset", "q8b-ram", "q8s", "Duplicate",
                 "q8b-disk=auto", "q8b-nvme=0", "q8b-nvme=1", "q8b-nsid=7"}
OtherWindow == [profile |-> "Other", matched |-> {}, storage |-> {}, extra |-> "None"]
\* Vary the fixed memory budget, storage selectors and forbidden inputs
\* independently. SeedAndMap has correct ADT/sidecar parity but is unsafe.
LargeWindows ==
  [profile : {"Adreno-12256"}, matched : SUBSET FixedWindowArgs, storage : {NativeArgs}, extra : {"None"}]
  \cup [profile : {"Adreno-12256"}, matched : {FixedWindowArgs}, storage : SUBSET NativeArgs, extra : {"None"}]
  \cup [profile : {"Adreno-12256"}, matched : {FixedWindowArgs}, storage : {NativeArgs}, extra : UnsafeInputs]

\* Three names suffice to distinguish a fresh attempt from both BOOT_FAIL.CNT
\* and the retained SHLOG001. Zero denotes an absent counter or a manual boot.
Attempts == 1..3
CounterIO == {"OK", "BadCounter", "WriteFailed"}
ArgLimits == {"ArgsTooLong", "NoRtcRoom"}
LogStates == {"Healthy", "Unhealthy", "Invalid", "OtherDisk", "OldLog"}
NoLog == [attempt |-> 0, status |-> "Missing"]

\* The same staged image can be installed on either disk. Use a non-default
\* namespace and include an unrelated disk with the same partition GUIDs.
Ufs == [path |-> "LUN0", nsid |-> 0]
Nvme == [path |-> "J3", nsid |-> 7]
BootDisks == {Ufs, Nvme}
MediaFaults == {"MissingParent", "WrongParent", "OtherTransport", "DuplicateParent",
                "BadLayout", "MediaChanged", "DuplicateAuto", "AutoWithUfs", "AutoWithNvme", "PresetNsid"}
NoDisk == [path |-> "None", nsid |-> 0]
NoHandoff == [parent |-> NoDisk, args |-> <<>>, attempt |-> 0, rtcAvailable |-> FALSE]

VARIABLES
  layout,
  buildEnv,
  espParent,
  imageReady,
  bootOrder,
  bootNext,
  bootNextSticky,   \* Hypothetical repeat-fault latch, independent of the modeled BootNext value
  autoBootFlag,
  oneShotFlag,
  enterFastbootFlag,
  bootFailCount,
  attempt,
  handoff,
  bootCheck,
  receipt,
  osState,
  staged,
  window,
  adtTrust,
  adtVroot,
  adtData,
  adtAddon,
  hasTrust,
  hasVroot,
  hasData,
  hasAddon,
  ipiMode

platform == <<layout, buildEnv, bootOrder, espParent>>
payload == <<imageReady, staged, window, adtTrust, adtVroot, adtData, adtAddon,
             hasTrust, hasVroot, hasData, hasAddon, ipiMode>>
flags == <<bootNext, bootNextSticky, autoBootFlag, oneShotFlag, enterFastbootFlag>>
counter == <<bootFailCount, attempt>>
health == <<counter, bootCheck, handoff, receipt>>
vars == <<platform, payload, flags, health, osState>>

runningAttempt == IF osState = "MacRunning" THEN handoff.attempt ELSE 0
DiskFaults == IF espParent = Nvme THEN MediaFaults \cup {"WrongNsid"} ELSE MediaFaults
BootChecks == CounterIO \cup ArgLimits \cup (IF window = OtherWindow THEN {} ELSE DiskFaults)

\* Space after resolving the selector and counting NSID (if needed) and
\* the attempt. The terminating NUL still has to fit in each boundary case.
RtcArgLength == 27
Remaining == CASE bootCheck = "ArgsTooLong" -> 0
               [] bootCheck = "NoRtcRoom" -> RtcArgLength
               [] OTHER -> RtcArgLength + 1

\* Only an older, non-automatic image may omit the sample for lack of space.
CheckPassed == bootCheck = "OK" \/ (window = OtherWindow /\ bootCheck = "NoRtcRoom")

TypeOK ==
  /\ layout \in Layouts
  /\ buildEnv \in BuildEnvs
  /\ espParent \in BootDisks
  /\ imageReady \in BOOLEAN
  /\ bootOrder = "UbuntuDefault"
  /\ bootNext \in {"None", "000A"}
  /\ bootNextSticky \in BOOLEAN
  /\ autoBootFlag \in BOOLEAN
  /\ oneShotFlag \in BOOLEAN
  /\ enterFastbootFlag \in BOOLEAN
  /\ bootFailCount \in 0..3
  /\ attempt \in Attempts \cup {0}
  /\ bootCheck \in BootChecks
  /\ handoff.parent \in BootDisks \cup {NoDisk}
  /\ handoff.attempt \in Attempts \cup {0}
  /\ handoff.rtcAvailable \in BOOLEAN
  /\ receipt \in {NoLog} \cup [attempt : Attempts \cup {0}, status : LogStates]
  /\ osState \in OsStates
  /\ staged \in BOOLEAN
  /\ window \in {OtherWindow} \cup LargeWindows
  /\ adtTrust \in BOOLEAN
  /\ adtVroot \in BOOLEAN
  /\ adtData \in BOOLEAN
  /\ adtAddon \in BOOLEAN
  /\ hasTrust \in BOOLEAN
  /\ hasVroot \in BOOLEAN
  /\ hasData \in BOOLEAN
  /\ hasAddon \in BOOLEAN
  /\ ipiMode \in IpiModes

Init ==
  /\ layout \in Layouts
  /\ buildEnv \in BuildEnvs
  /\ espParent = Ufs
  /\ imageReady = FALSE
  /\ bootOrder = "UbuntuDefault"
  /\ bootNext = "None"
  /\ bootNextSticky = FALSE
  /\ autoBootFlag = FALSE
  /\ oneShotFlag = FALSE
  /\ enterFastbootFlag = FALSE
  /\ bootFailCount = 0
  /\ attempt = 0
  /\ handoff = NoHandoff
  /\ bootCheck = "OK"
  /\ receipt = NoLog
  /\ osState = IF layout = "Standalone" THEN "Installer" ELSE "Ubuntu"
  /\ staged = FALSE
  /\ window = OtherWindow
  /\ adtTrust = FALSE
  /\ adtVroot = FALSE
  /\ adtData = FALSE
  /\ adtAddon = FALSE
  /\ hasTrust = FALSE
  /\ hasVroot = FALSE
  /\ hasData = FALSE
  /\ hasAddon = FALSE
  /\ ipiMode = "SingleCore"

\* Build & stage payload (Docker or Host) with strict ADT <-> sidecar parity
StagePayload ==
  /\ osState \in {"Installer", "Ubuntu"}
  /\ \E wantData \in BOOLEAN, mode \in IpiModes :
       /\ window' \in IF layout = "Standalone" /\ ~wantData /\ mode = "NativeSGI"
                      THEN {OtherWindow} \cup LargeWindows ELSE {OtherWindow}
       /\ staged' = (window' = OtherWindow \/ (window'.matched = FixedWindowArgs /\
                      window'.storage = NativeArgs /\ window'.extra = "None"))
       /\ imageReady' = (layout = "Standalone" /\ staged')
       /\ adtTrust' = TRUE
       /\ hasTrust' = TRUE
       /\ adtVroot' = TRUE
       /\ hasVroot' = TRUE
       /\ adtData' = (wantData \/ window'.extra \in {"RAMDisk", "PackedRAMDisk", "SeedAndMap"})
       /\ hasData' = (wantData \/ window'.extra \in {"scratch-data.img", "SeedAndMap"})
       /\ adtAddon' = (window' # OtherWindow)
       /\ hasAddon' = adtAddon'
       /\ ipiMode' = mode
  /\ UNCHANGED <<platform, flags, health, osState>>

\* Abstract completed installation via UFS EDL or the NVMe installer.
\* BOOTAA64.EFI, AUTO_BOOT.FLAG and BOOT_ARGS.TXT are identical on both.
InstallAndBootUefi ==
  /\ layout = "Standalone"
  /\ osState = "Installer"
  /\ imageReady
  /\ staged
  /\ espParent' \in IF window = OtherWindow THEN {Ufs} ELSE BootDisks
  /\ bootNextSticky' = FALSE
  /\ autoBootFlag' = TRUE
  /\ oneShotFlag' = FALSE
  /\ enterFastbootFlag' = FALSE
  /\ bootFailCount' = 0
  /\ attempt' = 0
  /\ handoff' = NoHandoff
  /\ osState' = "UEFI"
  /\ UNCHANGED <<layout, buildEnv, bootOrder, payload, bootNext, bootCheck, receipt>>

\* DualBootDev arms volatile BootNext=000A and one-shot BOOT_XNU.FLAG from Ubuntu
ArmBootNext ==
  /\ layout = "DualBootDev"
  /\ osState = "Ubuntu"
  /\ staged
  /\ bootNext = "None"
  /\ ~oneShotFlag
  /\ bootNext' = "000A"
  /\ oneShotFlag' = TRUE
  /\ UNCHANGED <<platform, payload, bootNextSticky, autoBootFlag, enterFastbootFlag, health, osState>>

RebootToUEFI ==
  /\ layout = "DualBootDev"
  /\ osState = "Ubuntu"
  /\ bootNext = "000A"
  /\ osState' = "UEFI"
  /\ bootNext' = "None"
  /\ UNCHANGED <<platform, payload, bootNextSticky, autoBootFlag, oneShotFlag, enterFastbootFlag, health>>

\* Direct selection and a failed USB handoff both call begin_auto_boot.
\* Vary one counter, argument capacity, selector or parent check per try.
SelectAutoBoot ==
  /\ osState = "UEFI"
  /\ autoBootFlag /\ ~oneShotFlag /\ ~enterFastbootFlag
  /\ osState' \in AutoChecks
  /\ bootCheck' \in BootChecks
  /\ UNCHANGED <<platform, payload, flags, counter, handoff, receipt>>

\* Match handle indices so even two identical answers are ambiguous.
OtherDisk == IF espParent = Nvme THEN Ufs ELSE Nvme
Visible ==
  CASE bootCheck = "MissingParent" -> <<>>
    [] bootCheck = "OtherTransport" -> <<OtherDisk>>
    [] bootCheck = "WrongParent" -> <<[espParent EXCEPT !.path = "Clone"]>>
    [] bootCheck = "WrongNsid" -> <<[espParent EXCEPT !.nsid = 1]>>
    [] bootCheck = "DuplicateParent" -> <<espParent, espParent>>
    [] OTHER -> <<OtherDisk, espParent>>
Parents == {i \in DOMAIN Visible : Visible[i] = espParent}
Parent == Visible[CHOOSE i \in Parents : TRUE]
Selectors ==
  CASE bootCheck = "DuplicateAuto" -> <<"q8b-disk=auto", "q8b-disk=auto">>
    [] bootCheck = "AutoWithUfs" -> <<"q8b-disk=auto", "q8b-nvme=0">>
    [] bootCheck = "AutoWithNvme" -> <<"q8b-disk=auto", "q8b-nvme=1">>
    [] bootCheck = "PresetNsid" -> <<"q8b-disk=auto", "q8b-nsid=7">>
    [] OTHER -> <<"q8b-disk=auto">>
CanRecord ==
  /\ bootCheck \notin {"BadCounter", "WriteFailed"}
  /\ Remaining > (IF window = OtherWindow THEN 0 ELSE RtcArgLength)
  /\ window = OtherWindow \/
       (Selectors = <<"q8b-disk=auto">> /\ Cardinality(Parents) = 1 /\
        bootCheck \notin {"BadLayout", "MediaChanged"})

\* Preserve the words on either side of the replaced or removed selector.
\* Older images abstract away the static prefix. All installed boots append
\* the optional board sample before any NSID and the mandatory attempt.
ResolvedArgs(id, available) ==
  LET nvme == Parent.path = "J3"
      transport == IF nvme THEN <<"q8b-nvme=1">> ELSE <<>>
      prefix == IF window = OtherWindow THEN <<>>
                ELSE <<"native-ufs-root=1">> \o transport \o <<"q8b-apfs=1">>
      rtc == IF available /\ Remaining > RtcArgLength THEN <<"q8b-rtc">> ELSE <<>>
      nsid == IF nvme THEN <<Parent.nsid>> ELSE <<>>
  IN prefix \o rtc \o nsid \o <<id>>

\* Only a valid, new, same-disk SHLOG001 can acknowledge the recorded attempt.
\* Reset locally before testing the limit. The ESP sees a single count+ID write.
HealthMatches ==
  /\ attempt # 0
  /\ receipt.attempt = attempt
  /\ receipt.status = "Healthy"

EffectiveCount == IF HealthMatches THEN 0 ELSE bootFailCount

BeginAutoBoot ==
  /\ osState \in AutoChecks
  /\ CanRecord
  /\ EffectiveCount < 3
  /\ bootFailCount' = EffectiveCount + 1
  /\ attempt' \in Attempts \ {attempt, receipt.attempt}
  /\ \E available \in BOOLEAN :
       handoff' = [parent |-> Parent, attempt |-> attempt', rtcAvailable |-> available,
                   args |-> ResolvedArgs(attempt', available)]
  /\ osState' = "AutoRecorded"
  /\ UNCHANGED <<platform, payload, flags, bootCheck, receipt>>

EnterFastboot ==
  /\ \/ osState = "UEFI" /\ enterFastbootFlag
     \/ osState \in AutoChecks /\ (~CanRecord \/ EffectiveCount >= 3)
  /\ enterFastbootFlag' = FALSE
  /\ bootCheck' = "OK"
  /\ osState' = "Fastboot"
  /\ UNCHANGED <<platform, payload, bootNext, bootNextSticky, autoBootFlag, oneShotFlag,
                 counter, handoff, receipt>>

\* Explicit repair (erase bootfail or oem clear-bootfail) removes the ESP record.
\* A plain reboot or a temporary boot leaves it in place.
ClearBootFailure ==
  /\ osState = "Fastboot"
  /\ autoBootFlag /\ bootFailCount > 0
  /\ bootFailCount' = 0
  /\ attempt' = 0
  /\ UNCHANGED <<platform, payload, flags, bootCheck, handoff, receipt, osState>>

PayloadReady ==
  /\ staged
  /\ adtTrust = hasTrust
  /\ adtVroot = hasVroot
  /\ adtData = hasData
  /\ adtAddon = hasAddon

FastbootLaunchMac ==
  /\ osState = "Fastboot"
  /\ PayloadReady
  /\ osState' = "MacRunning"
  /\ UNCHANGED <<platform, payload, flags, health>>

FastbootExit ==
  /\ osState = "Fastboot"
  /\ osState' \in IF layout = "DualBootDev" THEN {"Ubuntu"} ELSE {"UEFI", "Installer"}
  /\ UNCHANGED <<platform, payload, flags, health>>

CanLoad ==
  \/ osState = "AutoRecorded"
  \/ osState = "UEFI" /\ oneShotFlag /\ ~enterFastbootFlag

\* Only an installed auto boot receives the persisted ID via q8b-boot.
LaunchMac ==
  /\ CanLoad
  /\ PayloadReady
  /\ oneShotFlag' = FALSE
  /\ osState' = "MacRunning"
  /\ UNCHANGED <<platform, payload, bootNext, bootNextSticky, autoBootFlag, enterFastbootFlag, health>>

\* Abstract the committed BootLog samples and their validation by the reader.
\* A boot that never publishes leaves the previous block intact.
PublishHealth ==
  /\ osState = "MacRunning"
  /\ receipt' \in {[attempt |-> runningAttempt, status |-> s] : s \in LogStates}
  /\ UNCHANGED <<platform, payload, flags, counter, bootCheck, handoff, osState>>

\* Cold power cycle after normal use, or a failed load before BootLog ran.
ColdRestart ==
  /\ autoBootFlag
  /\ osState \in {"AutoRecorded", "MacRunning"}
  /\ handoff' = NoHandoff
  /\ osState' = "UEFI"
  /\ UNCHANGED <<platform, payload, flags, counter, bootCheck, receipt>>

\* Fault injection: model a probe/payload fault before StartImage returns.
\* A sticky BootNext is one hypothesis for repeated 05c6:900e, not a measured cause.
CrashdumpFault ==
  /\ CanLoad
  /\ bootNextSticky' = TRUE
  /\ handoff' = NoHandoff
  /\ osState' = "Crashdump900E"
  /\ UNCHANGED <<platform, payload, bootNext, autoBootFlag, oneShotFlag, enterFastbootFlag,
                 counter, bootCheck, receipt>>

\* Under this hypothesis a cold restart may revisit the same fault.
StickyRebootLoop ==
  /\ osState = "Crashdump900E"
  /\ bootNextSticky
  /\ UNCHANGED vars

\* Assume an external EDL 9008 or UEFI BootMenu recovery action is available.
EdlOrMenuRecover ==
  /\ osState = "Crashdump900E"
  /\ bootNextSticky' = FALSE
  /\ oneShotFlag' = FALSE
  /\ osState' = IF layout = "DualBootDev" THEN "Ubuntu" ELSE "Installer"
  /\ UNCHANGED <<platform, payload, bootNext, autoBootFlag, enterFastbootFlag, health>>

MacPanic ==
  /\ osState = "MacRunning"
  /\ osState' = "MacPanicked"
  /\ handoff' = NoHandoff
  /\ UNCHANGED <<platform, payload, flags, counter, bootCheck, receipt>>

MacHang ==
  /\ osState = "MacRunning"
  /\ osState' = "MacHung"
  /\ handoff' = NoHandoff
  /\ UNCHANGED <<platform, payload, flags, counter, bootCheck, receipt>>

RequestFastbootFromMac ==
  /\ layout = "Standalone"
  /\ osState = "MacRunning"
  /\ enterFastbootFlag' = TRUE
  /\ handoff' = NoHandoff
  /\ osState' = "UEFI"
  /\ UNCHANGED <<platform, payload, bootNext, bootNextSticky, autoBootFlag, oneShotFlag,
                 counter, bootCheck, receipt>>

RequestFastbootFromUbuntu ==
  \* Legacy ENTER_FASTBOOT.FLAG path abstracts the firmware selection step.
  \* UsbFastbootLifecycle models BootNext=000A and USB_FASTBOOT.FLAG separately.
  /\ layout = "DualBootDev"
  /\ osState = "Ubuntu"
  /\ staged
  /\ bootNext = "None"
  /\ enterFastbootFlag' = TRUE
  /\ bootNext' = "None"
  /\ osState' = "UEFI"
  /\ UNCHANGED <<platform, payload, bootNextSticky, autoBootFlag, oneShotFlag, health>>

Recover ==
  /\ osState \in {"MacPanicked", "MacHung"}
  /\ IF layout = "DualBootDev"
     THEN /\ bootOrder = "UbuntuDefault"
          /\ bootNext = "None"
          /\ ~oneShotFlag
          /\ osState' = "Ubuntu"
     ELSE osState' \in {"UEFI", "Installer"}
  /\ UNCHANGED <<platform, payload, flags, health>>

Next ==
  \/ StagePayload
  \/ InstallAndBootUefi
  \/ ArmBootNext
  \/ RebootToUEFI
  \/ RequestFastbootFromMac
  \/ RequestFastbootFromUbuntu
  \/ SelectAutoBoot
  \/ BeginAutoBoot
  \/ EnterFastboot
  \/ ClearBootFailure
  \/ FastbootLaunchMac
  \/ FastbootExit
  \/ LaunchMac
  \/ PublishHealth
  \/ ColdRestart
  \/ CrashdumpFault
  \/ StickyRebootLoop
  \/ EdlOrMenuRecover
  \/ MacPanic
  \/ MacHang
  \/ Recover

Spec ==
  Init /\ [][Next]_vars
  /\ WF_vars(Recover)
  /\ WF_vars(SelectAutoBoot)
  /\ WF_vars(BeginAutoBoot)
  /\ WF_vars(EnterFastboot)
  /\ WF_vars(LaunchMac)
  \* AlwaysRecoverable assumes eventual external intervention while enabled.
  \* TLC cannot establish that this intervention works on a physical Q8B.
  /\ WF_vars(EdlOrMenuRecover)

DualBootOrderPreserved == layout = "DualBootDev" => bootOrder = "UbuntuDefault"

\* Reject the candidate before flash, including a failed restage over a good build.
FixedWindowBudget ==
  /\ (window # OtherWindow =>
        IF window.matched = FixedWindowArgs /\ window.storage = NativeArgs /\ window.extra = "None"
        THEN staged /\ imageReady
        ELSE osState = "Installer" /\ ~staged /\ ~imageReady)
  /\ (osState = "AutoRecorded" \/ runningAttempt # 0 => staged /\ imageReady)

NativeBootPolicy ==
  window # OtherWindow /\ (staged \/ imageReady \/ osState # "Installer") =>
    /\ ~adtData /\ ~hasData /\ adtAddon /\ hasAddon
    /\ window.storage = {"q8b-apfs=1", "data-persist=2", "log-reserve=32", "data-fua=1", "q8b-disk=auto"}
    /\ window.extra \notin UnsafeInputs

BootDiskBinding ==
  /\ (handoff.attempt = 0 <=> handoff = NoHandoff)
  /\ (handoff # NoHandoff => osState \in {"AutoRecorded", "MacRunning"} /\ handoff.attempt = attempt)
  /\ (osState \in AutoChecks /\ ~CheckPassed =>
        /\ ~ENABLED BeginAutoBoot
        /\ ENABLED (Next /\ osState' = "Fastboot" /\ UNCHANGED counter))
  /\ (osState = "AutoRecorded" \/ runningAttempt # 0 =>
        /\ CheckPassed
        /\ handoff.parent = espParent
        /\ LET prefix == CASE window = OtherWindow -> <<>>
                           [] espParent = Nvme -> <<"native-ufs-root=1", "q8b-nvme=1", "q8b-apfs=1">>
                           [] OTHER -> <<"native-ufs-root=1", "q8b-apfs=1">>
               rtc == IF handoff.rtcAvailable /\ bootCheck # "NoRtcRoom" THEN <<"q8b-rtc">> ELSE <<>>
               required == IF espParent = Nvme THEN <<espParent.nsid, attempt>> ELSE <<attempt>>
           IN handoff.args = prefix \o rtc \o required)

AdtSidecarConsistency ==
  staged => (
    /\ adtTrust = hasTrust
    /\ adtVroot = hasVroot
    /\ adtData = hasData
    /\ adtAddon = hasAddon
  )

GicSgiValidForSc8280xp ==
  /\ MaxIntid = 992
  /\ ipiMode # "SpiIpi1004"

StandaloneAutoBootPersistent ==
  (layout = "Standalone" /\ osState \in {"MacRunning", "MacPanicked", "MacHung"}) => autoBootFlag

DualBootOneShotConsumed ==
  (layout = "DualBootDev" /\ osState \in {"MacRunning", "MacPanicked", "MacHung"}) => (bootNext = "None" /\ ~oneShotFlag)

FastbootFailsafeBounded ==
  bootFailCount <= 3

AttemptBinding ==
  /\ (attempt = 0 <=> bootFailCount = 0)
  /\ (layout = "DualBootDev" => ~autoBootFlag /\ bootFailCount = 0)
  /\ (osState \in AutoChecks \cup {"AutoRecorded"} => autoBootFlag /\ ~oneShotFlag)
  /\ (osState = "AutoRecorded" => attempt # 0 /\ attempt # receipt.attempt /\ handoff.attempt = attempt)

\* Witness both entries, a pre-log failure, a healthy reboot, and recovery
\* with and without clearing the counter. No fairness assumption forces repair.
RetryCoverage ==
  /\ (osState = "Installer" /\ ~staged /\ window = OtherWindow =>
        /\ ENABLED (Next /\ window' = OtherWindow /\ imageReady')
        /\ \A candidate \in LargeWindows : ENABLED (Next /\ window' = candidate))
  /\ (osState = "Installer" =>
        IF staged THEN \A disk \in (IF window = OtherWindow THEN {Ufs} ELSE {Ufs, Nvme}) :
             ENABLED (Next /\ osState' = "UEFI" /\ espParent' = disk /\ autoBootFlag' /\ bootFailCount' = 0)
        ELSE ENABLED (Next /\ staged'))
  /\ (osState = "UEFI" /\ autoBootFlag /\ ~enterFastbootFlag =>
        \A path \in AutoChecks, check \in BootChecks :
          ENABLED (Next /\ osState' = path /\ bootCheck' = check))
  /\ (osState \in AutoChecks /\ CheckPassed /\ EffectiveCount < 3 =>
        \A available \in BOOLEAN :
          ENABLED (Next /\ osState' = "AutoRecorded" /\ handoff'.rtcAvailable = available))
  /\ (osState = "AutoRecorded" =>
        /\ ENABLED (Next /\ osState' = "UEFI" /\ UNCHANGED receipt)
        /\ ENABLED (Next /\ osState' = "MacRunning" /\ runningAttempt' = attempt))
  /\ (osState = "MacRunning" /\ autoBootFlag =>
        /\ ENABLED (Next /\ osState' = "UEFI" /\ ~enterFastbootFlag' /\ UNCHANGED receipt)
        /\ \A s \in LogStates :
             ENABLED (Next /\ receipt' = [attempt |-> runningAttempt, status |-> s]))
  /\ (osState = "Fastboot" /\ autoBootFlag =>
        /\ ENABLED (Next /\ osState' = "UEFI" /\ UNCHANGED counter)
        /\ ENABLED (Next /\ osState' = "MacRunning" /\ runningAttempt' = 0 /\ UNCHANGED counter)
        /\ (bootFailCount = 3 =>
              ENABLED (Next /\ osState' = "Fastboot" /\ bootFailCount' = 0 /\ attempt' = 0)))

CounterWriteOrder ==
  [][ /\ (osState' = "AutoRecorded" =>
            osState \in AutoChecks /\ CheckPassed /\ attempt' # attempt /\ UNCHANGED receipt)
      /\ (osState \in AutoChecks /\ ~CheckPassed => osState' = "Fastboot" /\ UNCHANGED counter)
      /\ (espParent' # espParent => InstallAndBootUefi)
      /\ (osState' # "AutoRecorded" /\ ~ClearBootFailure /\ ~InstallAndBootUefi => UNCHANGED counter)
      /\ (osState' = "MacRunning" /\ osState # "MacRunning" =>
            IF osState = "AutoRecorded" THEN runningAttempt' = attempt
            ELSE runningAttempt' = 0 /\ (osState = "Fastboot" \/ oneShotFlag))
      /\ (receipt' # receipt => osState = "MacRunning" /\ receipt'.attempt = runningAttempt)
    ]_vars

\* A surviving healthy block for a different ID must not buy another try.
StaleReceiptIgnored ==
  [][ (osState \in AutoChecks /\ CheckPassed /\
       (attempt = 0 \/ receipt.attempt # attempt \/ receipt.status # "Healthy")) =>
        IF bootFailCount = 3 THEN osState' = "Fastboot" /\ UNCHANGED counter
        ELSE osState' = "AutoRecorded" /\ bootFailCount' = bootFailCount + 1
    ]_vars

HealthyBootRearms ==
  (osState \in AutoChecks /\ CheckPassed /\ attempt # 0 /\
   receipt = [attempt |-> attempt, status |-> "Healthy"])
    ~> (osState = "AutoRecorded" /\ bootFailCount = 1)

AlwaysRecoverable ==
  [](osState \in {"MacPanicked", "MacHung", "Crashdump900E"} => <>(osState \in {"Ubuntu", "Installer", "Fastboot", "MacRunning"}))

FailsafeReachesFastboot ==
  (layout = "Standalone" /\ osState \in {"UEFI"} \cup AutoChecks /\ bootFailCount = 3 /\ ~HealthMatches)
    ~> (osState = "Fastboot" /\ bootFailCount = 3)

=============================================================================
