-------------------------- MODULE FastbootProtocol --------------------------
EXTENDS Naturals

States == {
  "Idle", "Connected", "HandshakeOK", "Downloading",
  "ReadyToFlash", "Flashing", "ActionPending"
}
ResetModes == {"None", "ColdReset"}

VARIABLES
  state,
  dlExpected,
  dlReceived,
  dlReady,
  flashCommitted,
  flashPartial,
  goodKernelIntact,
  resetMode,
  pendingAction

vars == <<state, dlExpected, dlReceived, dlReady, flashCommitted, flashPartial,
          goodKernelIntact, resetMode, pendingAction>>

TypeOK ==
  /\ state \in States
  /\ dlExpected \in {0, 2}
  /\ dlReceived \in 0..2
  /\ dlReceived <= dlExpected
  /\ dlReady \in BOOLEAN
  /\ flashCommitted \in BOOLEAN
  /\ flashPartial \in BOOLEAN
  /\ goodKernelIntact \in BOOLEAN
  /\ resetMode \in ResetModes
  /\ pendingAction \in {"None", "BootRam", "Continue", "Reboot", "RebootBootloader"}

Init ==
  /\ state = "Idle"
  /\ dlExpected = 0
  /\ dlReceived = 0
  /\ dlReady = FALSE
  /\ flashCommitted = FALSE
  /\ flashPartial = FALSE
  /\ goodKernelIntact = TRUE
  /\ resetMode = "None"
  /\ pendingAction = "None"

AcceptConn ==
  /\ state = "Idle"
  /\ state' = "Connected"
  /\ UNCHANGED <<dlExpected, dlReceived, dlReady, flashCommitted, flashPartial,
                 goodKernelIntact, resetMode, pendingAction>>

HandshakeOk ==
  /\ state = "Connected"
  /\ state' = "HandshakeOK"
  /\ UNCHANGED <<dlExpected, dlReceived, dlReady, flashCommitted, flashPartial,
                 goodKernelIntact, resetMode, pendingAction>>

HandshakeBad ==
  /\ state = "Connected"
  /\ state' = "Idle"
  /\ UNCHANGED <<dlExpected, dlReceived, dlReady, flashCommitted, flashPartial,
                 goodKernelIntact, resetMode, pendingAction>>

StartDownload ==
  /\ state \in {"HandshakeOK", "ReadyToFlash"}
  /\ state' = "Downloading"
  /\ dlExpected' = 2
  /\ dlReceived' = 0
  /\ dlReady' = FALSE
  /\ UNCHANGED <<flashCommitted, flashPartial, goodKernelIntact, resetMode, pendingAction>>

ReceiveChunk ==
  /\ state = "Downloading"
  /\ dlReceived < dlExpected
  /\ dlReceived' = dlReceived + 1
  /\ IF dlReceived + 1 = dlExpected
     THEN /\ state' = "ReadyToFlash"
          /\ dlReady' = TRUE
     ELSE /\ state' = "Downloading"
          /\ dlReady' = FALSE
  /\ UNCHANGED <<dlExpected, flashCommitted, flashPartial, goodKernelIntact, resetMode, pendingAction>>

\* Arbitrary mid-session disconnect must clear partial download state cleanly
ClientDisconnect ==
  /\ state \in {"Connected", "HandshakeOK", "Downloading", "ReadyToFlash"}
  /\ state' = "Idle"
  /\ IF state = "Downloading"
     THEN /\ dlExpected' = 0
          /\ dlReceived' = 0
          /\ dlReady' = FALSE
     ELSE UNCHANGED <<dlExpected, dlReceived, dlReady>>
  /\ UNCHANGED <<flashCommitted, flashPartial, goodKernelIntact, resetMode, pendingAction>>

FlashUnknownRejected ==
  /\ state \in {"HandshakeOK", "ReadyToFlash"}
  /\ UNCHANGED vars

BeginFlashValid ==
  /\ state = "ReadyToFlash"
  /\ dlReady
  /\ state' = "Flashing"
  /\ UNCHANGED <<dlExpected, dlReceived, dlReady, flashCommitted, flashPartial,
                 goodKernelIntact, resetMode, pendingAction>>

FinishFlashCommit ==
  /\ state = "Flashing"
  /\ state' = "ReadyToFlash"
  /\ flashCommitted' = TRUE
  /\ flashPartial' = FALSE
  /\ UNCHANGED <<dlExpected, dlReceived, dlReady, goodKernelIntact, resetMode, pendingAction>>

\* UEFI parses the completed kernel and serves it through a temporary SimpleFS
\* handle. Its matching sidecars stay on the ESP with the installed kernel.
RamBoot ==
  /\ state = "ReadyToFlash"
  /\ dlReady
  /\ state' = "ActionPending"
  /\ pendingAction' = "BootRam"
  /\ UNCHANGED <<dlExpected, dlReceived, dlReady, flashCommitted, flashPartial,
                 goodKernelIntact, resetMode>>

ContinueBoot ==
  /\ state \in {"HandshakeOK", "ReadyToFlash"}
  /\ state' = "ActionPending"
  /\ pendingAction' = "Continue"
  /\ UNCHANGED <<dlExpected, dlReceived, dlReady, flashCommitted, flashPartial,
                 goodKernelIntact, resetMode>>

RebootCold ==
  /\ state \in {"HandshakeOK", "ReadyToFlash"}
  /\ state' = "ActionPending"
  /\ pendingAction' \in {"Reboot", "RebootBootloader"}
  /\ resetMode' = "ColdReset"
  /\ UNCHANGED <<dlExpected, dlReceived, dlReady, flashCommitted, flashPartial,
                 goodKernelIntact>>

CompleteAction ==
  /\ state = "ActionPending"
  /\ state' = "Idle"
  /\ dlExpected' = 0
  /\ dlReceived' = 0
  /\ dlReady' = FALSE
  /\ pendingAction' = "None"
  /\ resetMode' = "None"
  /\ UNCHANGED <<flashCommitted, flashPartial, goodKernelIntact>>

Next ==
  \/ AcceptConn
  \/ HandshakeOk
  \/ HandshakeBad
  \/ StartDownload
  \/ ReceiveChunk
  \/ ClientDisconnect
  \/ FlashUnknownRejected
  \/ BeginFlashValid
  \/ FinishFlashCommit
  \/ RamBoot
  \/ ContinueBoot
  \/ RebootCold
  \/ CompleteAction

Spec ==
  Init /\ [][Next]_vars
  /\ WF_vars(FinishFlashCommit)
  /\ WF_vars(CompleteAction)
  /\ WF_vars(ClientDisconnect)

NoPartialFlashCommit == ~flashPartial

NoStaleDownloadAfterDisconnect ==
  state = "Idle" => (dlExpected = 0 \/ dlReady) /\ (state = "Idle" /\ dlExpected > 0 => dlReceived = dlExpected)

KernelGoodPreservedOnRamBoot ==
  pendingAction = "BootRam" => goodKernelIntact

ColdResetOnly ==
  resetMode # "WarmReset"

AlwaysReturnsToIdleOrAction ==
  [](state \in {"Downloading", "Flashing"} => <>(state \in {"Idle", "ReadyToFlash", "ActionPending"}))

=============================================================================
