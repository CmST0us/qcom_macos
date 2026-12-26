----------------------------- MODULE M4Console -----------------------------
EXTENDS Naturals

\* One worker per boot. A and B represent distinct eight-byte tag suffixes.
\* 0, 1, 2 cover initial zero, gaps, replay and out-of-order requests.
Tags == {"A", "B"}
Commands == {"Key", "Pointer", "Preview"}
BadFrames == {"Truncated", "BadMagic", "BadCRC"}
Packets == [tag : Tags, number : 0..2, kind : Commands \cup BadFrames \cup {"DispatchError"}]
IdlePacket == [tag |-> "A", number |-> 0, kind |-> "Truncated"]
Replies == {"OK", "ERR"}
Settled == Replies \cup {"Ignored"}

VARIABLES uart, hid, buildTag, phase, packet, last
boot == <<uart, hid, buildTag>>
vars == <<boot, phase, packet, last>>

Init ==
    /\ uart \in 0..2 /\ hid \in 0..3 /\ buildTag \in Tags \cup {"Malformed"}
    /\ phase = "Idle" /\ packet = IdlePacket /\ last = 0

\* Present a candidate on the wire even when the console is disabled.
Receive ==
    /\ phase = "Idle" /\ phase' = "Pending" /\ packet' \in Packets
    /\ UNCHANGED last

Handle ==
    /\ phase = "Pending" /\ UNCHANGED packet
    /\ IF uart = 1 /\ hid = 1 /\ buildTag \in Tags /\ packet.tag = buildTag
          /\ packet.kind \notin BadFrames /\ packet.number > last
       THEN /\ last' = packet.number
            \* Q8BConsole consumes the number before dispatch, including on ERR.
            /\ phase' = IF packet.kind = "DispatchError" THEN "ERR" ELSE "OK"
       ELSE /\ phase' = "Ignored" /\ UNCHANGED last

Retire ==
    /\ phase \in Settled /\ phase' = "Idle" /\ packet' = IdlePacket
    /\ UNCHANGED last

Next == UNCHANGED boot /\ (Receive \/ Handle \/ Retire)
Spec == Init /\ [][Next]_vars /\ WF_vars(phase = "Pending" /\ Next)

TypeOK ==
    /\ uart \in 0..2 /\ hid \in 0..3 /\ buildTag \in Tags \cup {"Malformed"}
    /\ phase \in Settled \cup {"Idle", "Pending"}
    /\ packet \in Packets /\ last \in 0..2

ConsoleGate ==
    /\ (phase \in Replies =>
          /\ uart = 1 /\ hid = 1 /\ buildTag = packet.tag /\ last = packet.number
          /\ IF phase = "OK" THEN packet.kind \in Commands ELSE packet.kind = "DispatchError")
    /\ (uart # 1 \/ hid # 1 \/ buildTag \notin Tags => last = 0)

SequenceOrder ==
    [][ /\ IF phase = "Pending" /\ phase' \in Replies
           THEN last' > last /\ last' = packet.number
           ELSE UNCHANGED last
        /\ (phase = "Pending" /\ phase' = "Ignored" =>
              uart # 1 \/ hid # 1 \/ packet.tag # buildTag
              \/ packet.kind \in BadFrames \/ packet.number <= last)
      ]_vars

Resolved == (phase = "Pending") ~> (phase \in Settled)
=============================================================================
