------------------------ MODULE BootPipelineLifecycle ------------------------
EXTENDS Naturals

MaxIntid == 992   \* SC8280XP GICD_TYPER=0x7b041e (ITLines=30, 960 SPIs)

Layouts == {"StandaloneEDL", "DualBootDev"}
BuildEnvs == {"Docker", "Host"}
OsStates == {"EDL9008", "Ubuntu", "UEFI", "Fastboot", "Crashdump900E", "MacRunning", "MacPanicked", "MacHung"}
IpiModes == {"SingleCore", "NativeSGI"}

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
  osState,
  staged,
  adtTrust,
  adtVroot,
  adtData,
  adtAddon,
  hasTrust,
  hasVroot,
  hasData,
  hasAddon,
  ipiMode

vars == <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky, autoBootFlag,
          oneShotFlag, enterFastbootFlag, bootFailCount, osState, staged, adtTrust, adtVroot,
          adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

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
  /\ osState \in OsStates
  /\ staged \in BOOLEAN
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
  /\ osState = IF layout = "StandaloneEDL" THEN "EDL9008" ELSE "Ubuntu"
  /\ staged = FALSE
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
       /\ staged' = TRUE
       /\ adtTrust' = TRUE
       /\ hasTrust' = TRUE
       /\ adtVroot' = TRUE
       /\ hasVroot' = TRUE
       /\ adtData' = wantData
       /\ hasData' = wantData
       /\ adtAddon' = FALSE
       /\ hasAddon' = FALSE
       /\ ipiMode' = mode
       /\ edlBundleReady' = (layout = "StandaloneEDL")
  /\ UNCHANGED <<layout, buildEnv, bootOrder, bootNext, bootNextSticky, autoBootFlag, oneShotFlag,
                 enterFastbootFlag, bootFailCount, osState>>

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
  /\ osState' = "UEFI"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* DualBootDev arms volatile BootNext=000A and one-shot BOOT_XNU.FLAG from Ubuntu
ArmBootNext ==
  /\ layout = "DualBootDev"
  /\ osState = "Ubuntu"
  /\ staged
  /\ bootNext = "None"
  /\ ~oneShotFlag
  /\ bootNext' = "000A"
  /\ oneShotFlag' = TRUE
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNextSticky, autoBootFlag,
                 enterFastbootFlag, bootFailCount, osState, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

RebootToUEFI ==
  /\ layout = "DualBootDev"
  /\ osState = "Ubuntu"
  /\ bootNext = "000A"
  /\ osState' = "UEFI"
  /\ bootNext' = "None"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNextSticky, autoBootFlag,
                 oneShotFlag, enterFastbootFlag, bootFailCount, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* Q8BStart enters UEFI Fastboot when ENTER_FASTBOOT.FLAG is set or BOOT_FAIL.CNT >= 3
EnterFastboot ==
  /\ osState = "UEFI"
  /\ (enterFastbootFlag \/ (autoBootFlag /\ bootFailCount >= 3))
  /\ enterFastbootFlag' = FALSE
  /\ bootFailCount' = 0
  /\ osState' = "Fastboot"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky,
                 autoBootFlag, oneShotFlag, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* Fastboot updates staged kernel/ESP safely and boots back into macOS
FastbootLaunchMac ==
  /\ osState = "Fastboot"
  /\ staged
  /\ adtTrust = hasTrust
  /\ adtVroot = hasVroot
  /\ adtData = hasData
  /\ adtAddon = hasAddon
  /\ bootFailCount' = 0
  /\ osState' = "MacRunning"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky,
                 autoBootFlag, oneShotFlag, enterFastbootFlag, staged, adtTrust, adtVroot,
                 adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

FastbootExit ==
  /\ osState = "Fastboot"
  /\ osState' = IF layout = "DualBootDev" THEN "Ubuntu" ELSE "EDL9008"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky,
                 autoBootFlag, oneShotFlag, enterFastbootFlag, bootFailCount, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* Q8BStart consumes BOOT_XNU.FLAG (oneshot) or keeps AUTO_BOOT.FLAG (standalone auto)
LaunchMac ==
  /\ osState = "UEFI"
  /\ ~enterFastbootFlag
  /\ ~(autoBootFlag /\ bootFailCount >= 3)
  /\ staged
  /\ adtTrust = hasTrust
  /\ adtVroot = hasVroot
  /\ adtData = hasData
  /\ adtAddon = hasAddon
  /\ (oneShotFlag \/ autoBootFlag)
  /\ oneShotFlag' = FALSE
  /\ bootFailCount' = IF autoBootFlag THEN (IF bootFailCount < 3 THEN bootFailCount + 1 ELSE 3) ELSE 0
  /\ osState' = "MacRunning"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky,
                 autoBootFlag, enterFastbootFlag, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* Fault injection: model a probe/payload fault before StartImage returns.
\* A sticky BootNext is one hypothesis for repeated 05c6:900e, not a measured cause.
CrashdumpFault ==
  /\ osState = "UEFI"
  /\ ~enterFastbootFlag
  /\ ~(autoBootFlag /\ bootFailCount >= 3)
  /\ bootNextSticky' = TRUE
  /\ osState' = "Crashdump900E"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, autoBootFlag, oneShotFlag,
                 enterFastbootFlag, bootFailCount, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* Under this hypothesis a cold restart may revisit the same fault.
StickyRebootLoop ==
  /\ osState = "Crashdump900E"
  /\ bootNextSticky
  /\ osState' = "Crashdump900E"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky,
                 autoBootFlag, oneShotFlag, enterFastbootFlag, bootFailCount, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* Assume an external EDL 9008 or UEFI BootMenu recovery action is available.
EdlOrMenuRecover ==
  /\ osState = "Crashdump900E"
  /\ bootNextSticky' = FALSE
  /\ oneShotFlag' = FALSE
  /\ osState' = IF layout = "DualBootDev" THEN "Ubuntu" ELSE "EDL9008"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, autoBootFlag,
                 enterFastbootFlag, bootFailCount, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

MacPanic ==
  /\ osState = "MacRunning"
  /\ osState' = "MacPanicked"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky,
                 autoBootFlag, oneShotFlag, enterFastbootFlag, bootFailCount, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

MacHang ==
  /\ osState = "MacRunning"
  /\ osState' = "MacHung"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky,
                 autoBootFlag, oneShotFlag, enterFastbootFlag, bootFailCount, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

RequestFastbootFromMac ==
  /\ layout = "StandaloneEDL"
  /\ osState = "MacRunning"
  /\ enterFastbootFlag' = TRUE
  /\ osState' = "UEFI"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky,
                 autoBootFlag, oneShotFlag, bootFailCount, staged, adtTrust, adtVroot, adtData,
                 adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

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
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNextSticky, autoBootFlag,
                 oneShotFlag, bootFailCount, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

Recover ==
  /\ osState \in {"MacPanicked", "MacHung"}
  /\ IF layout = "DualBootDev"
     THEN /\ bootOrder = "UbuntuDefault"
          /\ bootNext = "None"
          /\ ~oneShotFlag
          /\ osState' = "Ubuntu"
     ELSE osState' \in {"UEFI", "EDL9008"}
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, bootNextSticky,
                 autoBootFlag, oneShotFlag, enterFastbootFlag, bootFailCount, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

Next ==
  \/ StagePayload
  \/ FlashEdlAndBootUefi
  \/ ArmBootNext
  \/ RebootToUEFI
  \/ RequestFastbootFromMac
  \/ RequestFastbootFromUbuntu
  \/ EnterFastboot
  \/ FastbootLaunchMac
  \/ FastbootExit
  \/ LaunchMac
  \/ CrashdumpFault
  \/ StickyRebootLoop
  \/ EdlOrMenuRecover
  \/ MacPanic
  \/ MacHang
  \/ Recover

Spec ==
  Init /\ [][Next]_vars
  /\ WF_vars(Recover)
  /\ WF_vars(EnterFastboot)
  /\ WF_vars(LaunchMac)
  \* AlwaysRecoverable assumes eventual external intervention while enabled.
  \* TLC cannot establish that this intervention works on a physical Q8B.
  /\ WF_vars(EdlOrMenuRecover)

DualBootOrderPreserved == layout = "DualBootDev" => bootOrder = "UbuntuDefault"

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

AlwaysRecoverable ==
  [](osState \in {"MacPanicked", "MacHung", "Crashdump900E"} => <>(osState \in {"Ubuntu", "EDL9008", "Fastboot", "MacRunning"}))

FailsafeReachesFastboot ==
  []((layout = "StandaloneEDL" /\ osState = "UEFI" /\ bootFailCount = 3) => <>(osState = "Fastboot"))

=============================================================================
