------------------------ MODULE BootPipelineLifecycle ------------------------
EXTENDS Naturals

MaxIntid == 992   \* SC8280XP GICD_TYPER=0x7b041e (ITLines=30, 960 SPIs)

Layouts == {"StandaloneEDL", "DualBootDev"}
BuildEnvs == {"Docker", "Host"}
AutoChecks == {"AutoCheck", "UsbFallback"}
OsStates == {"EDL9008", "Ubuntu", "UEFI", "AutoRecorded", "Fastboot", "Crashdump900E",
             "MacRunning", "MacPanicked", "MacHung"} \cup AutoChecks
IpiModes == {"SingleCore", "NativeSGI"}

\* A key matches only when it occurs once with the exact value. The other
\* profiles, including one-shot trials, keep their own packing rules.
FixedWindowArgs == {"vm_compressor=2", "vm_compression_limit=294912",
                    "vm_max_num_swap_files=1", "kern.compressor_pool_multiplier=3"}
NativeArgs == {"q8b-apfs=1", "data-persist=2", "log-reserve=32", "data-fua=1"}
UnsafeInputs == {"scratch-data.img", "RAMDisk", "PackedRAMDisk", "SeedAndMap",
                 "seed_identity", "data_uuid", "data_volume_uuid", "data_sha256",
                 "data-init-empty", "data-reset", "q8b-ram", "q8s", "Duplicate"}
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
LogStates == {"Healthy", "Unhealthy", "Invalid", "OtherDisk", "OldLog"}
NoLog == [attempt |-> 0, status |-> "Missing"]

VARIABLES
  layout,
  buildEnv,
  edlBundleReady,
  bootOrder,
  bootNext,
  bootNextSticky,   \* Hypothetical repeat-fault latch, independent of the modeled BootNext value
  autoBootFlag,
  oneShotFlag,
  enterFastbootFlag,
  bootFailCount,
  attempt,
  counterIO,
  runningAttempt,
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

platform == <<layout, buildEnv, bootOrder>>
payload == <<edlBundleReady, staged, window, adtTrust, adtVroot, adtData, adtAddon,
             hasTrust, hasVroot, hasData, hasAddon, ipiMode>>
flags == <<bootNext, bootNextSticky, autoBootFlag, oneShotFlag, enterFastbootFlag>>
counter == <<bootFailCount, attempt>>
health == <<counter, counterIO, runningAttempt, receipt>>
vars == <<platform, payload, flags, health, osState>>

TypeOK ==
  /\ layout \in Layouts
  /\ buildEnv \in BuildEnvs
  /\ edlBundleReady \in BOOLEAN
  /\ bootOrder = "UbuntuDefault"
  /\ bootNext \in {"None", "000A"}
  /\ bootNextSticky \in BOOLEAN
  /\ autoBootFlag \in BOOLEAN
  /\ oneShotFlag \in BOOLEAN
  /\ enterFastbootFlag \in BOOLEAN
  /\ bootFailCount \in 0..3
  /\ attempt \in Attempts \cup {0}
  /\ counterIO \in CounterIO
  /\ runningAttempt \in Attempts \cup {0}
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
  /\ edlBundleReady = FALSE
  /\ bootOrder = "UbuntuDefault"
  /\ bootNext = "None"
  /\ bootNextSticky = FALSE
  /\ autoBootFlag = FALSE
  /\ oneShotFlag = FALSE
  /\ enterFastbootFlag = FALSE
  /\ bootFailCount = 0
  /\ attempt = 0
  /\ counterIO = "OK"
  /\ runningAttempt = 0
  /\ receipt = NoLog
  /\ osState = IF layout = "StandaloneEDL" THEN "EDL9008" ELSE "Ubuntu"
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
  /\ osState \in {"EDL9008", "Ubuntu"}
  /\ \E wantData \in BOOLEAN, mode \in IpiModes :
       /\ window' \in IF layout = "StandaloneEDL" /\ ~wantData /\ mode = "NativeSGI"
                      THEN {OtherWindow} \cup LargeWindows ELSE {OtherWindow}
       /\ staged' = (window' = OtherWindow \/ (window'.matched = FixedWindowArgs /\
                      window'.storage = NativeArgs /\ window'.extra = "None"))
       /\ edlBundleReady' = (layout = "StandaloneEDL" /\ staged')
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

\* Standalone EDL flash installs Q8BStart as BOOTAA64.EFI with persistent AUTO_BOOT.FLAG
FlashEdlAndBootUefi ==
  /\ layout = "StandaloneEDL"
  /\ osState = "EDL9008"
  /\ edlBundleReady
  /\ staged
  /\ bootNextSticky' = FALSE
  /\ autoBootFlag' = TRUE
  /\ oneShotFlag' = FALSE
  /\ enterFastbootFlag' = FALSE
  /\ bootFailCount' = 0
  /\ attempt' = 0
  /\ osState' = "UEFI"
  /\ UNCHANGED <<platform, payload, bootNext, counterIO, runningAttempt, receipt>>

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
\* counterIO describes the counter read and, if needed, the next write.
SelectAutoBoot ==
  /\ osState = "UEFI"
  /\ autoBootFlag /\ ~oneShotFlag /\ ~enterFastbootFlag
  /\ osState' \in AutoChecks
  /\ counterIO' \in CounterIO
  /\ UNCHANGED <<platform, payload, flags, counter, runningAttempt, receipt>>

\* Only a valid, new, same-disk SHLOG001 can acknowledge the recorded attempt.
\* Reset locally before testing the limit. The ESP sees a single count+ID write.
HealthMatches ==
  /\ attempt # 0
  /\ receipt.attempt = attempt
  /\ receipt.status = "Healthy"

EffectiveCount == IF HealthMatches THEN 0 ELSE bootFailCount

BeginAutoBoot ==
  /\ osState \in AutoChecks
  /\ counterIO = "OK"
  /\ EffectiveCount < 3
  /\ bootFailCount' = EffectiveCount + 1
  /\ attempt' \in Attempts \ {attempt, receipt.attempt}
  /\ osState' = "AutoRecorded"
  /\ UNCHANGED <<platform, payload, flags, counterIO, runningAttempt, receipt>>

EnterFastboot ==
  /\ \/ osState = "UEFI" /\ enterFastbootFlag
     \/ osState \in AutoChecks /\ (counterIO # "OK" \/ EffectiveCount >= 3)
  /\ enterFastbootFlag' = FALSE
  /\ counterIO' = "OK"
  /\ osState' = "Fastboot"
  /\ UNCHANGED <<platform, payload, bootNext, bootNextSticky, autoBootFlag, oneShotFlag,
                 counter, runningAttempt, receipt>>

\* Explicit repair (erase bootfail or oem clear-bootfail) removes the ESP record.
\* A plain reboot or a temporary boot leaves it in place.
ClearBootFailure ==
  /\ osState = "Fastboot"
  /\ autoBootFlag /\ bootFailCount > 0
  /\ bootFailCount' = 0
  /\ attempt' = 0
  /\ UNCHANGED <<platform, payload, flags, counterIO, runningAttempt, receipt, osState>>

PayloadReady ==
  /\ staged
  /\ adtTrust = hasTrust
  /\ adtVroot = hasVroot
  /\ adtData = hasData
  /\ adtAddon = hasAddon

FastbootLaunchMac ==
  /\ osState = "Fastboot"
  /\ PayloadReady
  /\ runningAttempt' = 0
  /\ osState' = "MacRunning"
  /\ UNCHANGED <<platform, payload, flags, counter, counterIO, receipt>>

FastbootExit ==
  /\ osState = "Fastboot"
  /\ osState' \in IF layout = "DualBootDev" THEN {"Ubuntu"} ELSE {"UEFI", "EDL9008"}
  /\ UNCHANGED <<platform, payload, flags, health>>

CanLoad ==
  \/ osState = "AutoRecorded"
  \/ osState = "UEFI" /\ oneShotFlag /\ ~enterFastbootFlag

\* Only an installed auto boot receives the persisted ID via q8b-boot.
LaunchMac ==
  /\ CanLoad
  /\ PayloadReady
  /\ oneShotFlag' = FALSE
  /\ runningAttempt' = IF autoBootFlag THEN attempt ELSE 0
  /\ osState' = "MacRunning"
  /\ UNCHANGED <<platform, payload, bootNext, bootNextSticky, autoBootFlag, enterFastbootFlag,
                 counter, counterIO, receipt>>

\* Abstract the committed BootLog samples and their validation by the reader.
\* A boot that never publishes leaves the previous block intact.
PublishHealth ==
  /\ osState = "MacRunning"
  /\ receipt' \in {[attempt |-> runningAttempt, status |-> s] : s \in LogStates}
  /\ UNCHANGED <<platform, payload, flags, counter, counterIO, runningAttempt, osState>>

\* Cold power cycle after normal use, or a failed load before BootLog ran.
ColdRestart ==
  /\ autoBootFlag
  /\ osState \in {"AutoRecorded", "MacRunning"}
  /\ runningAttempt' = 0
  /\ osState' = "UEFI"
  /\ UNCHANGED <<platform, payload, flags, counter, counterIO, receipt>>

\* Fault injection: model a probe/payload fault before StartImage returns.
\* A sticky BootNext is one hypothesis for repeated 05c6:900e, not a measured cause.
CrashdumpFault ==
  /\ CanLoad
  /\ bootNextSticky' = TRUE
  /\ osState' = "Crashdump900E"
  /\ UNCHANGED <<platform, payload, bootNext, autoBootFlag, oneShotFlag, enterFastbootFlag, health>>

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
  /\ osState' = IF layout = "DualBootDev" THEN "Ubuntu" ELSE "EDL9008"
  /\ UNCHANGED <<platform, payload, bootNext, autoBootFlag, enterFastbootFlag, health>>

MacPanic ==
  /\ osState = "MacRunning"
  /\ osState' = "MacPanicked"
  /\ runningAttempt' = 0
  /\ UNCHANGED <<platform, payload, flags, counter, counterIO, receipt>>

MacHang ==
  /\ osState = "MacRunning"
  /\ osState' = "MacHung"
  /\ runningAttempt' = 0
  /\ UNCHANGED <<platform, payload, flags, counter, counterIO, receipt>>

RequestFastbootFromMac ==
  /\ layout = "StandaloneEDL"
  /\ osState = "MacRunning"
  /\ enterFastbootFlag' = TRUE
  /\ runningAttempt' = 0
  /\ osState' = "UEFI"
  /\ UNCHANGED <<platform, payload, bootNext, bootNextSticky, autoBootFlag, oneShotFlag,
                 counter, counterIO, receipt>>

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
     ELSE osState' \in {"UEFI", "EDL9008"}
  /\ UNCHANGED <<platform, payload, flags, health>>

Next ==
  \/ StagePayload
  \/ FlashEdlAndBootUefi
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
        THEN staged /\ edlBundleReady
        ELSE osState = "EDL9008" /\ ~staged /\ ~edlBundleReady)
  /\ (osState = "AutoRecorded" \/ runningAttempt # 0 => staged /\ edlBundleReady)

NativeBootPolicy ==
  window # OtherWindow /\ (staged \/ edlBundleReady \/ osState # "EDL9008") =>
    /\ ~adtData /\ ~hasData /\ adtAddon /\ hasAddon
    /\ window.storage = {"q8b-apfs=1", "data-persist=2", "log-reserve=32", "data-fua=1"}
    /\ window.extra \notin UnsafeInputs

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
  (layout = "StandaloneEDL" /\ osState \in {"MacRunning", "MacPanicked", "MacHung"}) => autoBootFlag

DualBootOneShotConsumed ==
  (layout = "DualBootDev" /\ osState \in {"MacRunning", "MacPanicked", "MacHung"}) => (bootNext = "None" /\ ~oneShotFlag)

FastbootFailsafeBounded ==
  bootFailCount <= 3

AttemptBinding ==
  /\ (attempt = 0 <=> bootFailCount = 0)
  /\ (layout = "DualBootDev" => ~autoBootFlag /\ bootFailCount = 0)
  /\ (osState \in AutoChecks \cup {"AutoRecorded"} => autoBootFlag /\ ~oneShotFlag)
  /\ (osState = "AutoRecorded" => attempt # 0 /\ attempt # receipt.attempt)
  /\ (runningAttempt # 0 => osState = "MacRunning" /\ runningAttempt = attempt)

\* Witness both entries, a pre-log failure, a healthy reboot, and recovery
\* with and without clearing the counter. No fairness assumption forces repair.
RetryCoverage ==
  /\ (osState = "EDL9008" /\ ~staged /\ window = OtherWindow =>
        /\ ENABLED (Next /\ window' = OtherWindow /\ edlBundleReady')
        /\ \A candidate \in LargeWindows : ENABLED (Next /\ window' = candidate))
  /\ (osState = "EDL9008" =>
        IF staged THEN ENABLED (Next /\ osState' = "UEFI" /\ autoBootFlag' /\ bootFailCount' = 0)
        ELSE ENABLED (Next /\ staged'))
  /\ (osState = "UEFI" /\ autoBootFlag /\ ~enterFastbootFlag =>
        \A path \in AutoChecks, io \in CounterIO :
          ENABLED (Next /\ osState' = path /\ counterIO' = io))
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
            osState \in AutoChecks /\ counterIO = "OK" /\ attempt' # attempt /\ UNCHANGED receipt)
      /\ (osState \in AutoChecks /\ counterIO # "OK" => osState' = "Fastboot")
      /\ (osState' # "AutoRecorded" /\ ~ClearBootFailure /\ ~FlashEdlAndBootUefi => UNCHANGED counter)
      /\ (osState' = "MacRunning" /\ osState # "MacRunning" =>
            IF osState = "AutoRecorded" THEN runningAttempt' = attempt
            ELSE runningAttempt' = 0 /\ (osState = "Fastboot" \/ oneShotFlag))
      /\ (receipt' # receipt => osState = "MacRunning" /\ receipt'.attempt = runningAttempt)
    ]_vars

\* A surviving healthy block for a different ID must not buy another try.
StaleReceiptIgnored ==
  [][ (osState \in AutoChecks /\ counterIO = "OK" /\
       (attempt = 0 \/ receipt.attempt # attempt \/ receipt.status # "Healthy")) =>
        IF bootFailCount = 3 THEN osState' = "Fastboot" /\ UNCHANGED counter
        ELSE osState' = "AutoRecorded" /\ bootFailCount' = bootFailCount + 1
    ]_vars

HealthyBootRearms ==
  (osState \in AutoChecks /\ counterIO = "OK" /\ attempt # 0 /\
   receipt = [attempt |-> attempt, status |-> "Healthy"])
    ~> (osState = "AutoRecorded" /\ bootFailCount = 1)

AlwaysRecoverable ==
  [](osState \in {"MacPanicked", "MacHung", "Crashdump900E"} => <>(osState \in {"Ubuntu", "EDL9008", "Fastboot", "MacRunning"}))

FailsafeReachesFastboot ==
  (layout = "StandaloneEDL" /\ osState \in {"UEFI"} \cup AutoChecks /\ bootFailCount = 3 /\ ~HealthMatches)
    ~> (osState = "Fastboot" /\ bootFailCount = 3)

=============================================================================
