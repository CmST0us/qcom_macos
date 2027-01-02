----------------------------- MODULE UartDebugConsole -----------------------------
EXTENDS Naturals

\* One worker per boot. A and B are distinct eight-byte tag suffixes.
\* Three fresh numbers allow connect, a failed transfer, then a retry.
Tags == {"A", "B"}
Numbers == 0..3
Commands == {"Key", "Pointer", "Preview"}
\* Restart is exactly {6,1,0,0,0,0,0,0}. BadRestart includes nonzero padding.
BenchCommands == Commands \cup {"Restart"}
BadFrames == {"Truncated", "BadMagic", "BadCRC"}
\* Type 4 subcommands 0, 1, 2. BadControl represents an unknown opcode
\* or nonzero size/checksum on a control. BadLength is outside 14..1514.
Network == {"Close", "Connect", "Frame", "BadControl", "BadLength"}
Kinds == Commands \cup Network \cup {"DispatchError", "Restart"}
\* Challenge each type 4 operation with a bad envelope. Key represents
\* the common pre-dispatch rejection path for the original console.
Packets == [tag : Tags, number : Numbers, kind : Kinds, header : {"Valid"}]
           \cup [tag : Tags, number : Numbers, kind : {"Key", "Connect", "Close", "Frame"},
                 header : BadFrames]
IdlePacket == [tag |-> "A", number |-> 0, kind |-> "Key", header |-> "Truncated"]
BenchPackets == Packets \cup [tag : Tags, number : Numbers, kind : {"Restart"}, header : BadFrames]
                        \cup [tag : Tags, number : Numbers, kind : {"BadRestart", "Radio"}, header : {"Valid"}]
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
AckResults == {"Confirmed", "Missed"}
RestartResults == {"ScheduleFailed", "Scheduled"}
AckPhases == {"Sent", "WriteFailed"} \cup AckResults \cup RestartResults

\* A/B represent distinct low 32-bit suffixes of nonzero q8b-boot IDs.
\* SignIn represents an already validated qcom_macos_persistent_login() trial.
Legacy == [bench |-> FALSE, commission |-> 0, attempt |-> "Absent", fault |-> "Trial"]
SignIn == [Legacy EXCEPT !.fault = "SignIn"]
\* Vary one extra policy mismatch independently of build, opt-in and ID.
ResidentCases == [bench : BOOLEAN, commission : 0..2, attempt : Tags \cup {"Zero", "Absent"},
                  fault : {"None", "NoAPFS", "LegacyInit", "NoFua", "NoUsb", "NoDisplay",
                           "Reset", "AutoReset", "LoginTrace", "Radio", "Uart", "BuildTag", "TrialArgs"}]

VARIABLES mode, uart, hid, buildTag, ram, persist, phase, packet, last, link, signal
boot == <<mode, uart, hid, buildTag, ram, persist>>
vars == <<boot, phase, packet, last, link, signal>>

Resident == mode \notin {Legacy, SignIn}
\* A resident image missing q8b-boot must also fail closed without trial credentials.
Installed == mode.attempt # "Absent"
Tag == IF Installed THEN mode.attempt ELSE buildTag
Enabled == hid = 1 /\
    IF Installed THEN mode.bench /\ mode.commission = 1 /\ mode.attempt \in Tags
                      /\ persist = 2 /\ ram = 0 /\ mode.fault = "None"
    ELSE uart = 1 /\ buildTag \in Tags
Trial == ~Installed /\ ((ram = 1 /\ persist = 0) \/ mode = SignIn)
Matches == signal.tag = Tag /\ signal.number = last
Fresh == Enabled /\ packet.tag = Tag /\ packet.header = "Valid" /\ packet.number > last

TrialBoot ==
    /\ uart \in 0..2 /\ hid \in 0..3 /\ buildTag \in Tags \cup {"Malformed"}
    \* Missing arguments fold into the rejecting defaults 0 and 1.
    \* Exercise disabled consoles with the most permissive network mode.
    /\ IF uart = 1 /\ hid = 1 /\ buildTag \in Tags
       THEN ram \in 0..2 /\ persist \in 0..2 ELSE ram = 1 /\ persist = 0
    /\ mode \in (IF ram = 0 /\ persist = 2 THEN {Legacy, SignIn} ELSE {Legacy})

ResidentBoot ==
    /\ mode \in ResidentCases
    /\ hid \in 0..1 /\ ram \in 0..1 /\ persist \in 0..2
    \* Even a zero attempt must not fall through to valid trial credentials.
    /\ (mode.fault = "TrialArgs" => Installed)
    /\ uart = IF mode.fault \in {"Uart", "TrialArgs"} THEN 1 ELSE 0
    /\ buildTag = IF mode.fault \in {"BuildTag", "TrialArgs"} THEN "A" ELSE "Malformed"

Init ==
    /\ (TrialBoot \/ ResidentBoot)
    \* A passive QBH1 transmission never starts the resident RX worker.
    /\ phase = IF Resident /\ ~Enabled THEN "Passive" ELSE "Idle"
    /\ packet = IdlePacket /\ last = 0
    /\ link = "Down" /\ signal = NoSignal

Receive ==
    /\ phase = "Idle" /\ link # "Lost"
    /\ phase' = "Pending" /\ packet' \in (IF Installed THEN BenchPackets ELSE Packets)
    /\ UNCHANGED <<last, link, signal>>

\* Include stale lines observed while the host is down. Forwarded means
\* the record passed validation, independent of host socket backpressure.
ObserveRecord ==
    /\ ~Installed /\ phase = "Idle" /\ link # "Lost"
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
    IF Installed THEN /\ phase' = IF packet.kind \in BenchCommands THEN "OK" ELSE "ERR"
                      /\ UNCHANGED <<link, signal>>
    ELSE IF Trial /\ packet.kind = "Connect" THEN Connect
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

\* A complete board ACK permits scheduling even if the host never sees it.
\* A wrong tag/number stands for no matching ACK before the deadline.
WriteAck ==
    /\ Installed /\ phase \in Replies
    /\ phase' \in {"Sent", "WriteFailed"}
    /\ UNCHANGED <<packet, last, link, signal>>

ObserveAck ==
    /\ phase = "Sent" /\ signal' \in Signals
    /\ phase' = IF signal'.tag = Tag /\ signal'.number = last THEN "Confirmed" ELSE "Missed"
    /\ UNCHANGED <<packet, last, link>>

ScheduleRestart ==
    /\ phase \in AckResults /\ packet.kind = "Restart"
    /\ phase' \in RestartResults
    /\ UNCHANGED <<packet, last, link, signal>>

Done == IF Installed THEN phase \in RestartResults \cup {"Ignored", "WriteFailed"}
                          \/ (phase \in AckResults /\ packet.kind # "Restart")
        ELSE phase \in Settled \cup RecordResults
Working == phase \in Busy \/ (Installed /\ phase \in Replies \cup {"Sent"})
           \/ (phase \in AckResults /\ packet.kind = "Restart")

Retire ==
    /\ Done /\ phase # "Scheduled" /\ phase' = "Idle" /\ packet' = IdlePacket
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
        \/ WriteAck \/ ObserveAck \/ ScheduleRestart \/ Retire \/ LosePeer \/ Disconnect
        \/ (phase \in {"Passive", "Scheduled"} /\ UNCHANGED vars))

Spec == Init /\ [][Next]_vars /\ WF_vars((Working \/ link = "Lost") /\ Next)

TypeOK ==
    /\ mode \in ResidentCases \cup {Legacy, SignIn}
    /\ uart \in 0..2 /\ hid \in 0..3 /\ buildTag \in Tags \cup {"Malformed"}
    /\ ram \in 0..2 /\ persist \in 0..2
    /\ phase \in Settled \cup Busy \cup RecordResults \cup {"Idle", "Passive"} \cup AckPhases
    /\ packet \in BenchPackets /\ last \in Numbers
    /\ IF phase \in RecordResults THEN signal \in Records ELSE signal \in Signals
    /\ link \in {"Down", "Offered", "Up", "Lost"}

ConsoleGate ==
    /\ (phase \in Replies \cup Transfer \cup {"Ack"} \cup AckPhases =>
          /\ Enabled /\ Tag = packet.tag /\ last = packet.number
          /\ packet.header = "Valid")
    /\ (phase = "OK" => packet.kind \in Commands \cup {"Connect", "Close", "Frame"}
                         \/ (Installed /\ packet.kind = "Restart"))
    /\ (phase = "ERR" => packet.kind \in Network \cup {"DispatchError", "BadRestart", "Radio"}
                          \/ (~Installed /\ packet.kind = "Restart"))
    /\ (~Installed => (Enabled <=> uart = 1 /\ hid = 1 /\ buildTag \in Tags))
    /\ (~Enabled => last = 0)

CommissionGate ==
    /\ (Resident =>
        /\ (phase # "Passive" <=> mode.bench /\ mode.commission = 1 /\ mode.attempt \in Tags
              /\ hid = 1 /\ ram = 0 /\ persist = 2 /\ mode.fault = "None")
        /\ link = "Down" /\ phase \notin Transfer \cup RecordResults \cup {"Ack"}
        /\ (phase = "OK" => packet.kind \in BenchCommands))
    /\ (phase \in RestartResults => Installed /\ packet.kind = "Restart")
    /\ (phase \in AckResults =>
          (phase = "Confirmed" <=> signal.tag = packet.tag /\ signal.number = packet.number))

\* Witness both ACK outcomes and the successful and failed thread starts.
ConsoleProgress ==
    /\ (Installed /\ phase = "Idle" /\ last + 1 \in Numbers =>
          \A kind \in BenchCommands \cup {"BadRestart", "Radio", "Connect"} :
              ENABLED (Next /\ phase' = "Pending" /\ packet'.kind = kind
                       /\ packet'.header = "Valid" /\ packet'.tag = Tag /\ packet'.number > last))
    /\ (phase = "Pending" /\ Fresh =>
          CASE packet.kind \in Commands \/ (Installed /\ packet.kind = "Restart") ->
                 ENABLED (Next /\ phase' = "OK")
            [] Installed \/ packet.kind = "Restart" -> ENABLED (Next /\ phase' = "ERR")
            [] OTHER -> TRUE)
    /\ (Installed /\ phase \in Replies =>
          \A p \in {"Sent", "WriteFailed"} : ENABLED (Next /\ phase' = p))
    /\ (phase = "Sent" => \A p \in AckResults : ENABLED (Next /\ phase' = p))
    /\ (phase \in AckResults /\ packet.kind = "Restart" =>
          \A p \in RestartResults : ENABLED (Next /\ phase' = p))

NetworkGate ==
    /\ (link # "Down" \/ phase \in Transfer \/ phase = "Ack"
        \/ (phase = "OK" /\ packet.kind \in Network) =>
           /\ uart = 1 /\ hid = 1 /\ buildTag \in Tags
           /\ ((mode = Legacy /\ ram = 1 /\ persist = 0) \/ (mode = SignIn /\ ram = 0 /\ persist = 2)))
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
        /\ (phase = "Pending" =>
              (phase' = "Ignored" <=> ~Enabled \/ packet.tag # Tag
                  \/ packet.header \in BadFrames \/ packet.number <= last))
        /\ (phase' = "Ignored" => UNCHANGED <<link, signal>>)
      ]_vars

AckOrder ==
    [][ /\ (phase' \in {"Sent", "WriteFailed"} <=> Installed /\ phase \in Replies)
        /\ (phase' \in AckResults <=> phase = "Sent")
        /\ (phase' \in RestartResults <=> phase \in AckResults /\ packet.kind = "Restart")
        /\ (phase' \in AckPhases => UNCHANGED packet)
        /\ (phase \in {"WriteFailed", "ScheduleFailed"} => phase' = "Idle")
        /\ (phase \in {"Passive", "Scheduled"} => UNCHANGED vars)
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

Resolved == Working ~> Done
LinkExpires == (link = "Lost") ~> (link = "Down")
=============================================================================
