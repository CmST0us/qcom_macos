------------------------ MODULE BootPipelineLifecycle ------------------------
EXTENDS Naturals

MaxIntid == 992   \* SC8280XP GICD_TYPER=0x7b041e (ITLines=30, 960 SPIs)

Layouts == {"StandaloneEDL", "DualBootDev"}
BuildEnvs == {"Docker", "Host"}
OsStates == {"EDL9008", "Ubuntu", "UEFI", "MacRunning", "MacPanicked", "MacHung"}
IpiModes == {"SingleCore", "NativeSGI"}

VARIABLES
  layout,
  buildEnv,
  edlBundleReady,
  bootOrder,
  bootNext,
  autoBootFlag,
  oneShotFlag,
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

vars == <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, autoBootFlag, oneShotFlag,
          osState, staged, adtTrust, adtVroot, adtData, adtAddon,
          hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

TypeOK ==
  /\ layout \in Layouts
  /\ buildEnv \in BuildEnvs
  /\ edlBundleReady \in BOOLEAN
  /\ bootOrder = "UbuntuDefault"
  /\ bootNext \in {"None", "000A"}
  /\ autoBootFlag \in BOOLEAN
  /\ oneShotFlag \in BOOLEAN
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
  /\ autoBootFlag = FALSE
  /\ oneShotFlag = FALSE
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
  /\ UNCHANGED <<layout, buildEnv, bootOrder, bootNext, autoBootFlag, oneShotFlag, osState>>

\* Standalone EDL flash installs Q8BStart as BOOTAA64.EFI with persistent AUTO_BOOT.FLAG
FlashEdlAndBootUefi ==
  /\ layout = "StandaloneEDL"
  /\ osState = "EDL9008"
  /\ edlBundleReady
  /\ staged
  /\ autoBootFlag' = TRUE
  /\ oneShotFlag' = FALSE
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
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, autoBootFlag, osState, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

RebootToUEFI ==
  /\ layout = "DualBootDev"
  /\ osState = "Ubuntu"
  /\ bootNext = "000A"
  /\ osState' = "UEFI"
  /\ bootNext' = "None"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, autoBootFlag, oneShotFlag, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* Q8BStart consumes BOOT_XNU.FLAG (oneshot) or keeps AUTO_BOOT.FLAG (standalone auto)
LaunchMac ==
  /\ osState = "UEFI"
  /\ staged
  /\ adtTrust = hasTrust
  /\ adtVroot = hasVroot
  /\ adtData = hasData
  /\ adtAddon = hasAddon
  /\ (oneShotFlag \/ autoBootFlag)
  /\ oneShotFlag' = FALSE
  /\ osState' = "MacRunning"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, autoBootFlag, staged,
                 adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

MacPanic ==
  /\ osState = "MacRunning"
  /\ osState' = "MacPanicked"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, autoBootFlag, oneShotFlag,
                 staged, adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

MacHang ==
  /\ osState = "MacRunning"
  /\ osState' = "MacHung"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, autoBootFlag, oneShotFlag,
                 staged, adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

Recover ==
  /\ osState \in {"MacPanicked", "MacHung"}
  /\ IF layout = "DualBootDev"
     THEN /\ bootOrder = "UbuntuDefault"
          /\ bootNext = "None"
          /\ ~oneShotFlag
          /\ osState' = "Ubuntu"
     ELSE osState' = "EDL9008"
  /\ UNCHANGED <<layout, buildEnv, edlBundleReady, bootOrder, bootNext, autoBootFlag, oneShotFlag,
                 staged, adtTrust, adtVroot, adtData, adtAddon, hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

Next ==
  \/ StagePayload
  \/ FlashEdlAndBootUefi
  \/ ArmBootNext
  \/ RebootToUEFI
  \/ LaunchMac
  \/ MacPanic
  \/ MacHang
  \/ Recover

Spec == Init /\ [][Next]_vars /\ WF_vars(Recover)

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

AlwaysRecoverable ==
  [](osState \in {"MacPanicked", "MacHung"} => <>(osState \in {"Ubuntu", "EDL9008"}))

=============================================================================
