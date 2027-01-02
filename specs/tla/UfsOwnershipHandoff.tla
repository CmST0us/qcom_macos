------------------------- MODULE UfsOwnershipHandoff -------------------------
EXTENDS Naturals

SmmuRegSize == 1048576   \* 0x100000 (SC8280XP apps_smmu@0x15000000)
SmmuMinSpan == 974848    \* 0xEE000 = (128 + 110) * 4096

Owners == {"UEFI", "EarlyLog", "Quiesced", "NativeUfs", "PanicDump"}
ResetKinds == {"None", "PsciReset", "ColdPowerCycle"}

VARIABLES
  owner,
  utrlRunning,
  doorbellBusy,
  qcomMacosReady,
  bootLogState,      \* 0 off | 1 waiting | 2 active | 5 panic-flushed
  bootLogWasActive,  \* TRUE once bootLogState reached 2 in current boot
  smmuSpan,          \* mapped apps_smmu window size
  cb0BypassIntact,   \* CB[0] (SID 0xe0) remains in firmware VA64 bypass
  panicOccurred,
  bootLogFlushed,
  panicDumped,
  resetKind

vars == <<owner, utrlRunning, doorbellBusy, qcomMacosReady, bootLogState,
          bootLogWasActive, smmuSpan, cb0BypassIntact, panicOccurred,
          bootLogFlushed, panicDumped, resetKind>>

TypeOK ==
  /\ owner \in Owners
  /\ utrlRunning \in BOOLEAN
  /\ doorbellBusy \in BOOLEAN
  /\ qcomMacosReady \in BOOLEAN
  /\ bootLogState \in {0, 1, 2, 5}
  /\ bootLogWasActive \in BOOLEAN
  /\ smmuSpan = SmmuRegSize
  /\ cb0BypassIntact \in BOOLEAN
  /\ panicOccurred \in BOOLEAN
  /\ bootLogFlushed \in BOOLEAN
  /\ panicDumped \in BOOLEAN
  /\ resetKind \in ResetKinds

Init ==
  /\ owner = "UEFI"
  /\ utrlRunning = TRUE
  /\ doorbellBusy = FALSE
  /\ qcomMacosReady = FALSE
  /\ bootLogState = 0
  /\ bootLogWasActive = FALSE
  /\ smmuSpan = SmmuRegSize
  /\ cb0BypassIntact = TRUE
  /\ panicOccurred = FALSE
  /\ bootLogFlushed = FALSE
  /\ panicDumped = FALSE
  /\ resetKind = "None"

\* Early kernel: quiesce UEFI UTRL before binding radxa_q8b_ufs_log
QuiesceForEarlyLog ==
  /\ owner = "UEFI"
  /\ ~panicOccurred
  /\ ~doorbellBusy
  /\ utrlRunning
  /\ utrlRunning' = FALSE
  /\ owner' = "Quiesced"
  /\ UNCHANGED <<doorbellBusy, qcomMacosReady, bootLogState, bootLogWasActive,
                 smmuSpan, cb0BypassIntact, panicOccurred, bootLogFlushed,
                 panicDumped, resetKind>>

AttachEarlyLog ==
  /\ owner = "Quiesced"
  /\ ~panicOccurred
  /\ ~utrlRunning
  /\ ~doorbellBusy
  /\ ~qcomMacosReady
  /\ ~bootLogWasActive
  /\ owner' = "EarlyLog"
  /\ utrlRunning' = TRUE
  /\ qcomMacosReady' = TRUE
  /\ UNCHANGED <<doorbellBusy, bootLogState, bootLogWasActive, smmuSpan,
                 cb0BypassIntact, panicOccurred, bootLogFlushed, panicDumped, resetKind>>

\* radxa_q8b_ufs_log_handoff + hostStopQueue()
HandoffAndStopQueue ==
  /\ owner = "EarlyLog"
  /\ ~panicOccurred
  /\ ~doorbellBusy
  /\ qcomMacosReady' = FALSE
  /\ utrlRunning' = FALSE
  /\ owner' = "Quiesced"
  /\ UNCHANGED <<doorbellBusy, bootLogState, bootLogWasActive, smmuSpan,
                 cb0BypassIntact, panicOccurred, bootLogFlushed, panicDumped, resetKind>>

\* smmuBypassStream (reusing CB[0], native-ufs-coherent=0) + hostStartQueue()
StartNativeUfs ==
  /\ owner = "Quiesced"
  /\ ~panicOccurred
  /\ ~utrlRunning
  /\ ~doorbellBusy
  /\ ~qcomMacosReady
  /\ smmuSpan >= SmmuMinSpan
  /\ cb0BypassIntact
  /\ owner' = "NativeUfs"
  /\ utrlRunning' = TRUE
  /\ bootLogState' = 1
  /\ UNCHANGED <<doorbellBusy, qcomMacosReady, bootLogWasActive, smmuSpan,
                 cb0BypassIntact, panicOccurred, bootLogFlushed, panicDumped, resetKind>>

OpenBootLog ==
  /\ owner = "NativeUfs"
  /\ ~panicOccurred
  /\ bootLogState = 1
  /\ bootLogState' = 2
  /\ bootLogWasActive' = TRUE
  /\ UNCHANGED <<owner, utrlRunning, doorbellBusy, qcomMacosReady, smmuSpan,
                 cb0BypassIntact, panicOccurred, bootLogFlushed, panicDumped, resetKind>>

TriggerPanic ==
  /\ owner \in {"EarlyLog", "Quiesced", "NativeUfs"}
  /\ ~panicOccurred
  /\ panicOccurred' = TRUE
  /\ doorbellBusy' = FALSE
  /\ UNCHANGED <<owner, utrlRunning, qcomMacosReady, bootLogState, bootLogWasActive,
                 smmuSpan, cb0BypassIntact, bootLogFlushed, panicDumped, resetKind>>

\* BootReset.c Step 1: flush SHLOG001 first while NativeUfs still owns UTRLBA
FlushBootLogOnPanic ==
  /\ panicOccurred
  /\ bootLogState = 2
  /\ owner = "NativeUfs"
  /\ ~bootLogFlushed
  /\ bootLogState' = 5
  /\ bootLogFlushed' = TRUE
  /\ UNCHANGED <<owner, utrlRunning, doorbellBusy, qcomMacosReady, bootLogWasActive,
                 smmuSpan, cb0BypassIntact, panicOccurred, panicDumped, resetKind>>

\* A timed RAM trial can fail before IOPlatformExpert is ready. The early
\* logger already owns its queue and can finish its dump without a rebind.
DumpBeforePlatform ==
  /\ panicOccurred /\ ~panicDumped /\ owner = "EarlyLog"
  /\ qcomMacosReady /\ utrlRunning /\ ~doorbellBusy /\ ~bootLogWasActive
  /\ panicDumped' = TRUE
  /\ UNCHANGED <<owner, utrlRunning, doorbellBusy, qcomMacosReady, bootLogState,
                 bootLogWasActive, smmuSpan, cb0BypassIntact, panicOccurred,
                 bootLogFlushed, resetKind>>

\* BootReset.c Step 2: quiesce UTRL (if running) and rebind radxa_q8b_ufs_log_panic_dump()
QuiesceForPanicDump ==
  /\ panicOccurred
  /\ ~panicDumped
  /\ (bootLogState # 2 \/ bootLogFlushed)
  /\ ~doorbellBusy
  /\ utrlRunning
  /\ owner \in {"EarlyLog", "NativeUfs"}
  /\ owner' = "Quiesced"
  /\ utrlRunning' = FALSE
  /\ qcomMacosReady' = FALSE
  /\ UNCHANGED <<doorbellBusy, bootLogState, bootLogWasActive, smmuSpan,
                 cb0BypassIntact, panicOccurred, bootLogFlushed, panicDumped, resetKind>>

DumpPanicToEarlyLog ==
  /\ panicOccurred
  /\ ~panicDumped
  /\ owner = "Quiesced"
  /\ ~utrlRunning
  /\ ~doorbellBusy
  /\ (bootLogWasActive => bootLogFlushed)
  /\ owner' = "PanicDump"
  /\ utrlRunning' = TRUE
  /\ qcomMacosReady' = TRUE
  /\ panicDumped' = TRUE
  /\ UNCHANGED <<doorbellBusy, bootLogState, bootLogWasActive, smmuSpan,
                 cb0BypassIntact, panicOccurred, bootLogFlushed, resetKind>>

\* BootReset.c Step 3: PsciSystemReset after panic persistence
PsciResetAfterPanic ==
  /\ panicOccurred
  /\ panicDumped
  /\ resetKind = "None"
  /\ resetKind' = "PsciReset"
  /\ UNCHANGED <<owner, utrlRunning, doorbellBusy, qcomMacosReady, bootLogState,
                 bootLogWasActive, smmuSpan, cb0BypassIntact, panicOccurred,
                 bootLogFlushed, panicDumped>>

\* Cold power cycle or post-reset boot brings hardware back to UEFI
ColdRebootToUefi ==
  /\ (resetKind = "PsciReset" \/ (owner = "NativeUfs" /\ ~panicOccurred))
  /\ owner' = "UEFI"
  /\ utrlRunning' = TRUE
  /\ doorbellBusy' = FALSE
  /\ qcomMacosReady' = FALSE
  /\ bootLogState' = 0
  /\ bootLogWasActive' = FALSE
  /\ smmuSpan' = SmmuRegSize
  /\ cb0BypassIntact' = TRUE
  /\ panicOccurred' = FALSE
  /\ bootLogFlushed' = FALSE
  /\ panicDumped' = FALSE
  /\ resetKind' = "ColdPowerCycle"

ResumeFromUefi ==
  /\ resetKind = "ColdPowerCycle"
  /\ resetKind' = "None"
  /\ UNCHANGED <<owner, utrlRunning, doorbellBusy, qcomMacosReady, bootLogState,
                 bootLogWasActive, smmuSpan, cb0BypassIntact, panicOccurred,
                 bootLogFlushed, panicDumped>>

Next ==
  \/ QuiesceForEarlyLog
  \/ AttachEarlyLog
  \/ HandoffAndStopQueue
  \/ StartNativeUfs
  \/ OpenBootLog
  \/ TriggerPanic
  \/ FlushBootLogOnPanic
  \/ DumpBeforePlatform
  \/ QuiesceForPanicDump
  \/ DumpPanicToEarlyLog
  \/ PsciResetAfterPanic
  \/ ColdRebootToUefi
  \/ ResumeFromUefi

Fairness ==
  /\ WF_vars(FlushBootLogOnPanic)
  /\ WF_vars(QuiesceForPanicDump)
  /\ WF_vars(DumpPanicToEarlyLog)
  /\ WF_vars(PsciResetAfterPanic)

Spec == Init /\ [][Next]_vars /\ Fairness

MutualExclusionOwner ==
  /\ (qcomMacosReady => owner \in {"EarlyLog", "PanicDump"})
  /\ (owner = "NativeUfs" => ~qcomMacosReady)

QuiesceBeforeRebind ==
  [][((owner' # owner) /\ (owner' \in {"EarlyLog", "NativeUfs", "PanicDump"}))
     => (~utrlRunning /\ ~doorbellBusy)]_vars

SmmuBypassPreserved ==
  /\ cb0BypassIntact
  /\ smmuSpan <= SmmuRegSize
  /\ smmuSpan >= SmmuMinSpan

PanicFlushOrder ==
  /\ (panicOccurred /\ bootLogWasActive /\ panicDumped) => bootLogFlushed
  /\ (resetKind = "PsciReset" /\ panicOccurred) => panicDumped

NoCrashdumpWarmReset == resetKind # "EfiResetWarm"

EventuallyPersistsOnPanic ==
  [](panicOccurred => <>(panicDumped \/ bootLogFlushed))

=============================================================================
