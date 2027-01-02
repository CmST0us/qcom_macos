-------------------------- MODULE TypeCConnector --------------------------
EXTENDS Naturals

\* Two connectors share GLINK. Firmware owns VBUS: a powered dock is a
\* sink-side host, and a USB-only host can independently be a source.
Ports == {0, 1}
Off == [role |-> "none", cc |-> 0, dp |-> 0]
Modes == {
    Off,
    [role |-> "host",   cc |-> 1, dp |-> 0],
    [role |-> "device", cc |-> 1, dp |-> 0],
    [role |-> "host",   cc |-> 2, dp |-> 2],
    [role |-> "host",   cc |-> 1, dp |-> 4],
    [role |-> "none",   cc |-> 2, dp |-> 4]
}
Idle == [mux |-> Off, usb |-> "none", video |-> FALSE, audio |-> FALSE]
VARIABLES wanted, hpd, live, stopping
vars == <<wanted, hpd, live, stopping>>

Init == /\ wanted = [p \in Ports |-> Off]
        /\ hpd = [p \in Ports |-> FALSE]
        /\ live = [p \in Ports |-> Idle]
        /\ stopping = FALSE

Notify(p, mode, high) ==
    /\ ~stopping
    /\ high => mode.dp > 0
    /\ wanted' = [wanted EXCEPT ![p] = mode]
    /\ hpd' = [hpd EXCEPT ![p] = high]
    /\ UNCHANGED <<live, stopping>>

Shutdown ==
    /\ ~stopping
    /\ stopping' = TRUE
    /\ wanted' = [p \in Ports |-> Off]
    /\ hpd' = [p \in Ports |-> FALSE]
    /\ UNCHANGED live

\* Retiring resources can take multiple polls. Failed operations stutter.
Apply(p) ==
    LET old == live[p]
        next == wanted[p]
        change == old.mux # next
        stopDP == change \/ ~hpd[p]
    IN /\ UNCHANGED <<wanted, hpd, stopping>>
       /\ \/ /\ stopDP /\ old.audio
             /\ live' = [live EXCEPT ![p].audio = FALSE]
          \/ /\ stopDP /\ old.video /\ ~old.audio
             /\ live' = [live EXCEPT ![p].video = FALSE]
          \/ /\ change /\ ~old.video /\ old.usb # "none"
             /\ live' = [live EXCEPT ![p].usb = "none"]
          \/ /\ change /\ ~old.video /\ old.usb = "none"
             /\ live' = [live EXCEPT ![p].mux = next]
          \/ /\ ~change /\ old.usb # next.role
             /\ live' = [live EXCEPT ![p].usb = next.role]
          \/ /\ ~change /\ hpd[p] /\ ~old.video
             /\ live' = [live EXCEPT ![p].video = TRUE]
          \/ /\ ~change /\ hpd[p] /\ old.video /\ ~old.audio
             /\ live' = [live EXCEPT ![p].audio = TRUE]

Next == Shutdown \/ (\E p \in Ports:
            Apply(p) \/ (\E m \in Modes, high \in BOOLEAN: Notify(p, m, high)))
        \/ (stopping /\ (\A p \in Ports: live[p] = Idle) /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars /\ (\A p \in Ports: WF_vars(Apply(p)))

Wiring == \A p \in Ports:
    /\ live[p].mux \in Modes
    /\ live[p].usb \in {"none", live[p].mux.role}
    /\ live[p].audio => live[p].video
    /\ live[p].video => live[p].mux.dp \in {2, 4}

RemuxOnlyAfterDrain == [][\A p \in Ports:
    live'[p].mux # live[p].mux =>
        (~live[p].video /\ ~live[p].audio /\ live[p].usb = "none")]_vars
Isolation == [][\A p \in Ports:
    live'[p] # live[p] => live'[1-p] = live[1-p]]_vars
Drained == stopping ~> (\A p \in Ports: live[p] = Idle)
=============================================================================
