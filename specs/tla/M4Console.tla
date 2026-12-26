----------------------------- MODULE M4Console -----------------------------
EXTENDS Naturals

\* One worker per boot. A and B are distinct eight-byte tag suffixes.
\* Three fresh numbers allow connect, a failed transfer, then a retry.
Tags == {"A", "B"}
Numbers == 0..3
Commands == {"Key", "Pointer", "Preview"}
BadFrames == {"Truncated", "BadMagic", "BadCRC"}
\* Type 4 subcommands 0, 1, 2. BadControl represents an unknown opcode
\* or nonzero size/checksum on a control. BadLength is outside 14..1514.
Network == {"Close", "Connect", "Frame", "BadControl", "BadLength"}
Kinds == Commands \cup Network \cup {"DispatchError"}
\* Challenge each type 4 operation with a bad envelope. Key represents
\* the common pre-dispatch rejection path for the original console.
Packets == [tag : Tags, number : Numbers, kind : Kinds, header : {"Valid"}]
           \cup [tag : Tags, number : Numbers, kind : {"Key", "Connect", "Close", "Frame"},
                 header : BadFrames]
IdlePacket == [tag |-> "A", number |-> 0, kind |-> "Key", header |-> "Truncated"]
Signals == [tag : Tags, number : Numbers]
NoSignal == [tag |-> "A", number |-> 0]
\* Board-to-host NET lines have a tag, length, CRC and hex body, no sequence.
Records == [tag : Tags, body : {"Valid", "BadLength", "BadHex", "BadCRC", "Truncated"}]
RecordResults == {"Forwarded", "Dropped"}
Replies == {"OK", "ERR"}
Settled == Replies \cup {"Ignored"}
\* Outcomes of the hex stream after READY, separate from the Q8I1 CRC.
BodyResults == {"Complete", "BadHex", "BadBodyCRC", "RxRefused", "IdleTimeout", "Deadline"}
Transfer == {"Ready", "Partial"} \cup BodyResults
Busy == {"Pending", "Ack"} \cup Transfer

VARIABLES uart, hid, buildTag, ram, persist, phase, packet, last, link, signal
boot == <<uart, hid, buildTag, ram, persist>>
vars == <<boot, phase, packet, last, link, signal>>

Enabled == uart = 1 /\ hid = 1 /\ buildTag \in Tags
Trial == ram = 1 /\ persist = 0
Matches == signal.tag = buildTag /\ signal.number = last
Fresh == Enabled /\ packet.tag = buildTag /\ packet.header = "Valid" /\ packet.number > last

Init ==
    /\ uart \in 0..2 /\ hid \in 0..3 /\ buildTag \in Tags \cup {"Malformed"}
    \* Missing arguments fold into the rejecting defaults 0 and 1.
    \* Exercise disabled consoles with the most permissive network mode.
    /\ IF Enabled THEN ram \in 0..2 /\ persist \in 0..2 ELSE ram = 1 /\ persist = 0
    /\ phase = "Idle" /\ packet = IdlePacket /\ last = 0
    /\ link = "Down" /\ signal = NoSignal

Receive ==
    /\ phase = "Idle" /\ link # "Lost"
    /\ phase' = "Pending" /\ packet' \in Packets
    /\ UNCHANGED <<last, link, signal>>

\* Include stale lines observed while the host is down. Forwarded means
\* the record passed validation, independent of host socket backpressure.
ObserveRecord ==
    /\ phase = "Idle" /\ link # "Lost"
    /\ signal' \in Records
    /\ phase' = IF link = "Up" /\ signal'.tag = buildTag /\ signal'.body = "Valid"
                THEN "Forwarded" ELSE "Dropped"
    /\ UNCHANGED <<packet, last, link>>

\* The worker establishes the board link before the host observes ACK.
\* A wrong or missing signal represents no matching reply before timeout.
Connect ==
    \/ /\ phase' = "Ack" /\ link' = "Offered" /\ signal' \in Signals
    \/ /\ phase' = "ERR" /\ link' = "Down" /\ UNCHANGED signal

Dispatch ==
    IF Trial /\ packet.kind = "Connect" THEN Connect
    ELSE IF Trial /\ packet.kind = "Close"
         THEN phase' = "OK" /\ link' = "Down" /\ UNCHANGED signal
    ELSE IF Trial /\ packet.kind = "Frame" /\ link = "Up"
         THEN phase' = "Ready" /\ signal' \in Signals /\ UNCHANGED link
    ELSE /\ phase' = IF packet.kind \in Commands THEN "OK" ELSE "ERR"
         /\ UNCHANGED <<link, signal>>

Handle ==
    /\ phase = "Pending" /\ UNCHANGED packet
    /\ IF Fresh
       THEN /\ last' = packet.number
            /\ Dispatch
       ELSE /\ phase' = "Ignored" /\ UNCHANGED <<last, link, signal>>

\* OK/ERR denote board dispatch even when the host misses the ACK.
Acknowledge ==
    /\ phase = "Ack" /\ phase' = "OK"
    /\ link' = IF Matches THEN "Up" ELSE "Lost"
    /\ UNCHANGED <<packet, last, signal>>

\* The host writes at most once per matching READY. A missing body or
\* a partial one can stall for 250 ms or hit the 2 s whole-frame limit.
ReadBody ==
    /\ phase = "Ready"
    /\ phase' = IF Matches THEN "Partial" ELSE "IdleTimeout"
    /\ UNCHANGED <<packet, last, link, signal>>

FinishBody ==
    /\ phase = "Partial" /\ phase' \in BodyResults
    /\ UNCHANGED <<packet, last, link, signal>>

Deliver ==
    /\ phase \in BodyResults
    /\ phase' = IF phase = "Complete" THEN "OK" ELSE "ERR"
    /\ UNCHANGED <<packet, last, link, signal>>

Retire ==
    /\ phase \in Settled \cup RecordResults /\ phase' = "Idle" /\ packet' = IdlePacket
    /\ signal' = NoSignal /\ UNCHANGED <<last, link>>

\* Lost means no further refresh from this peer. Collapse the 30 s lease
\* expiry or worker shutdown into a single action between requests.
LosePeer ==
    /\ phase = "Idle" /\ link = "Up" /\ link' = "Lost"
    /\ UNCHANGED <<phase, packet, last, signal>>

Disconnect ==
    /\ phase = "Idle" /\ link = "Lost" /\ link' = "Down"
    /\ UNCHANGED <<phase, packet, last, signal>>

Next ==
    /\ UNCHANGED boot
    /\ (Receive \/ ObserveRecord \/ Handle \/ Acknowledge \/ ReadBody \/ FinishBody \/ Deliver
        \/ Retire \/ LosePeer \/ Disconnect)

Spec == Init /\ [][Next]_vars /\ WF_vars((phase \in Busy \/ link = "Lost") /\ Next)

TypeOK ==
    /\ uart \in 0..2 /\ hid \in 0..3 /\ buildTag \in Tags \cup {"Malformed"}
    /\ ram \in 0..2 /\ persist \in 0..2
    /\ phase \in Settled \cup Busy \cup RecordResults \cup {"Idle"}
    /\ packet \in Packets /\ last \in Numbers
    /\ IF phase \in RecordResults THEN signal \in Records ELSE signal \in Signals
    /\ link \in {"Down", "Offered", "Up", "Lost"}

ConsoleGate ==
    /\ (phase \in Replies \cup Transfer \cup {"Ack"} =>
          /\ uart = 1 /\ hid = 1 /\ buildTag = packet.tag /\ last = packet.number
          /\ packet.header = "Valid")
    /\ (phase = "OK" => packet.kind \in Commands \cup {"Connect", "Close", "Frame"})
    /\ (phase = "ERR" => packet.kind \in Network \cup {"DispatchError"})
    /\ (uart # 1 \/ hid # 1 \/ buildTag \notin Tags => last = 0)

NetworkGate ==
    /\ (link # "Down" \/ phase \in Transfer \/ phase = "Ack"
        \/ (phase = "OK" /\ packet.kind \in Network) =>
           uart = 1 /\ hid = 1 /\ buildTag \in Tags /\ ram = 1 /\ persist = 0)
    /\ (phase = "Ack" <=> link = "Offered")
    /\ (phase = "Ack" => packet.kind = "Connect")
    /\ (phase \in Transfer => packet.kind = "Frame" /\ link = "Up")
    /\ (phase = "OK" /\ packet.kind = "Close" => link = "Down")
    /\ (phase = "OK" /\ packet.kind = "Connect" =>
          link = (IF signal.tag = packet.tag /\ signal.number = packet.number THEN "Up" ELSE "Lost"))
    /\ (phase = "Partial" \/ (phase = "OK" /\ packet.kind = "Frame") =>
          link = "Up" /\ signal.tag = packet.tag /\ signal.number = packet.number)
    /\ (phase \in RecordResults =>
          (phase = "Forwarded" <=> link = "Up" /\ signal.tag = buildTag /\ signal.body = "Valid"))

\* Reject a model that makes safety vacuous by refusing every handshake,
\* every frame, or the retry after an incomplete frame.
NetworkProgress ==
    /\ (phase = "Pending" /\ Fresh /\ Trial =>
          CASE packet.kind = "Connect" -> ENABLED (Next /\ phase' = "Ack" /\ Matches')
            [] packet.kind = "Close" -> ENABLED (Next /\ phase' = "OK")
            [] packet.kind = "Frame" /\ link = "Up" -> ENABLED (Next /\ phase' = "Ready" /\ Matches')
            [] OTHER -> TRUE)
    /\ (phase = "Partial" => \A result \in BodyResults : ENABLED (Next /\ phase' = result))

SequenceOrder ==
    [][ /\ IF phase = "Pending" /\ phase' # "Ignored"
           THEN last' > last /\ last' = packet.number
           ELSE UNCHANGED last
        /\ (phase = "Pending" /\ phase' = "Ignored" =>
              /\ UNCHANGED link
              /\ (uart # 1 \/ hid # 1 \/ packet.tag # buildTag
                  \/ packet.header \in BadFrames \/ packet.number <= last))
      ]_vars

FrameOrder ==
    [][ /\ (link # "Up" /\ link' = "Up" => phase = "Ack" /\ Matches)
        /\ (phase = "Ack" => phase' = "OK")
        /\ (phase' = "Partial" <=> phase = "Ready" /\ Matches)
        /\ (phase' = "Complete" => phase = "Partial")
        /\ (phase' = "OK" /\ packet.kind = "Frame" => phase = "Complete")
        /\ (phase \in BodyResults =>
              phase' = (IF phase = "Complete" THEN "OK" ELSE "ERR") /\ UNCHANGED link)
        /\ (phase = "Idle" /\ link = "Lost" => link' = "Down")
      ]_vars

Resolved == (phase \in Busy) ~> (phase \in Settled)
LinkExpires == (link = "Lost") ~> (link = "Down")
=============================================================================
