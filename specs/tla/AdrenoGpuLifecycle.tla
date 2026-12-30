----------------------------- MODULE AdrenoGpuLifecycle -----------------------------
EXTENDS Naturals, Sequences

\* A cold boot has a single owner.  The CP first consumes a direct packet,
\* then an IB.  Two user VMs share one ring, switching only after retirement.
Clients == {"Test", "WindowServer"}
Steps == <<"Clock", "FaultLines", "SMMU", "HFI", "GX", "PAS", "Direct", "IB", "Publish">>
VARIABLES step, table, pending, completed, state, retained, sleepAck, gxOff
vars == <<step, table, pending, completed, state, retained, sleepAck, gxOff>>
Init ==
    /\ step = 0 /\ table = "Kernel" /\ pending = "None"
    /\ completed = {} /\ state = "Boot"
    /\ retained = FALSE /\ sleepAck = FALSE /\ gxOff = FALSE

Advance ==
    /\ state = "Boot" /\ step < Len(Steps)
    /\ step' = step + 1
    /\ state' = IF Steps[step + 1] = "Publish" THEN "Ready" ELSE "Boot"
    /\ retained' = (retained \/ Steps[step + 1] = "SMMU")
    /\ UNCHANGED <<table, pending, completed, sleepAck, gxOff>>

Submit ==
    /\ state = "Ready" /\ pending = "None"
    /\ \E client \in Clients \ completed :
         /\ table' = client /\ pending' = client
    /\ UNCHANGED <<step, state, completed, retained, sleepAck, gxOff>>

Retire ==
    /\ state \in {"Ready", "Closing"} /\ pending \in Clients
    /\ completed' = completed \cup {pending} /\ pending' = "None"
    /\ UNCHANGED <<step, state, table, retained, sleepAck, gxOff>>

Accept ==
    /\ state = "Ready" /\ completed = Clients /\ pending = "None"
    /\ state' = "Verified"
    /\ UNCHANGED <<step, table, pending, completed, retained, sleepAck, gxOff>>

\* Revoke submission first. A previously submitted job may still retire.
Close ==
    /\ state \in {"Ready", "Verified"} /\ state' = "Closing"
    /\ UNCHANGED <<step, table, pending, completed, retained, sleepAck, gxOff>>

Slumber ==
    /\ state = "Closing" /\ pending = "None"
    /\ state' = "Slumber" /\ sleepAck' = TRUE
    /\ UNCHANGED <<step, table, pending, completed, retained, gxOff>>

\* CM3 reset, completion of the RSCC sleep request and GX off are observed
\* before declaring power-down. Sleep may leave SEQ_BUSY asserted.
PowerOff ==
    /\ state = "Slumber" /\ sleepAck /\ state' = "Off" /\ gxOff' = TRUE
    /\ UNCHANGED <<step, table, pending, completed, retained, sleepAck>>

\* Failed route programming may already have published a table. Never free
\* a table on a timeout or re-use the same GPU until the platform resets.
Fail ==
    /\ state \in {"Boot", "Ready", "Closing", "Slumber"}
    /\ state' = "Stopped"
    /\ retained' = (retained \/ step = 2)
    /\ UNCHANGED <<step, table, pending, completed, sleepAck, gxOff>>

Reset ==
    /\ state \in {"Stopped", "Off"}
    /\ state' = "Reset" /\ retained' = FALSE
    /\ table' = "Kernel" /\ pending' = "None"
    /\ UNCHANGED <<step, completed, sleepAck, gxOff>>

Next == Advance \/ Submit \/ Retire \/ Accept \/ Close \/ Slumber \/ PowerOff \/ Fail \/ Reset
        \/ (state = "Reset" /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

Authentication == (state \in {"Ready", "Verified"} \/ pending \in Clients)
                  => step = Len(Steps)
Isolation == pending \in Clients => (table = pending /\ retained /\ pending \notin completed)
Lifetime == (step >= 3 /\ state # "Reset") => retained
HardwareProof == state = "Verified" => (completed = Clients /\ pending = "None")
DrainBeforeSleep == sleepAck => (pending = "None" /\ step = Len(Steps))
PowerSequence == (gxOff => sleepAck) /\ (state = "Off" => (gxOff /\ retained))
Recover == <>(state = "Reset")
=============================================================================
