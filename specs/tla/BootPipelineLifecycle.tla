------------------------ MODULE BootPipelineLifecycle ------------------------
EXTENDS Naturals

MaxIntid == 992   \* SC8280XP GICD_TYPER=0x7b041e (ITLines=30, 960 SPIs)

OsStates == {"Ubuntu", "UEFI", "MacRunning", "MacPanicked", "MacHung"}
IpiModes == {"SingleCore", "NativeSGI"}

VARIABLES
  bootOrder,
  bootNext,
  flagPresent,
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

vars == <<bootOrder, bootNext, flagPresent, osState, staged,
          adtTrust, adtVroot, adtData, adtAddon,
          hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

TypeOK ==
  /\ bootOrder = "UbuntuDefault"
  /\ bootNext \in {"None", "000A"}
  /\ flagPresent \in BOOLEAN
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
  /\ bootOrder = "UbuntuDefault"
  /\ bootNext = "None"
  /\ flagPresent = FALSE
  /\ osState = "Ubuntu"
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

\* Stage payload with strict ADT memory-map <-> sidecar parity
StagePayload ==
  /\ osState = "Ubuntu"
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
  /\ UNCHANGED <<bootOrder, bootNext, flagPresent, osState>>

ArmBootNext ==
  /\ osState = "Ubuntu"
  /\ staged
  /\ bootNext = "None"
  /\ ~flagPresent
  /\ bootNext' = "000A"
  /\ flagPresent' = TRUE
  /\ UNCHANGED <<bootOrder, osState, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

RebootToUEFI ==
  /\ osState = "Ubuntu"
  /\ bootNext = "000A"
  /\ osState' = "UEFI"
  /\ bootNext' = "None"   \* volatile BootNext auto-cleared by UEFI BDS
  /\ UNCHANGED <<bootOrder, flagPresent, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* Q8BStart consumes BOOT_XNU.FLAG and calls DarwinBoot after parity verification
LaunchMac ==
  /\ osState = "UEFI"
  /\ flagPresent
  /\ staged
  /\ adtTrust = hasTrust
  /\ adtVroot = hasVroot
  /\ adtData = hasData
  /\ adtAddon = hasAddon
  /\ flagPresent' = FALSE
  /\ osState' = "MacRunning"
  /\ UNCHANGED <<bootOrder, bootNext, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

MacPanic ==
  /\ osState = "MacRunning"
  /\ osState' = "MacPanicked"
  /\ UNCHANGED <<bootOrder, bootNext, flagPresent, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

MacHang ==
  /\ osState = "MacRunning"
  /\ osState' = "MacHung"
  /\ UNCHANGED <<bootOrder, bootNext, flagPresent, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

\* Either PSCI reset (panic) or Port C2 cold power-cycle returns to Ubuntu via BootOrder
RecoverToUbuntu ==
  /\ osState \in {"MacPanicked", "MacHung"}
  /\ bootOrder = "UbuntuDefault"
  /\ bootNext = "None"
  /\ ~flagPresent
  /\ osState' = "Ubuntu"
  /\ UNCHANGED <<bootOrder, bootNext, flagPresent, staged, adtTrust, adtVroot, adtData, adtAddon,
                 hasTrust, hasVroot, hasData, hasAddon, ipiMode>>

Next ==
  \/ StagePayload
  \/ ArmBootNext
  \/ RebootToUEFI
  \/ LaunchMac
  \/ MacPanic
  \/ MacHang
  \/ RecoverToUbuntu

Spec == Init /\ [][Next]_vars /\ WF_vars(RecoverToUbuntu)

BootOrderPreserved == bootOrder = "UbuntuDefault"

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

OneShotConsumedInMac ==
  osState \in {"MacRunning", "MacPanicked", "MacHung"} => (bootNext = "None" /\ ~flagPresent)

AlwaysRecoverableToUbuntu ==
  [](osState \in {"MacPanicked", "MacHung"} => <>(osState = "Ubuntu"))

=============================================================================
