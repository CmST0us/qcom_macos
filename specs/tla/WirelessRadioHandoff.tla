----------------------------- MODULE WirelessRadioHandoff -----------------------------
EXTENDS Naturals, FiniteSets, Sequences

\* One RAM trial (q8b-radio=1, q8b-usb=1, data-persist=0) or a UART
\* control boot. Each normal run names its goal. Race interleaves both
\* workers, early stop and first failure. One MT7925 interface 0 per boot:
\* a detach invalidates the trial, including between release and takeover.
\* Evaluate all compatible goals on the same trace, without cloning the
\* entire adverse graph for each choice of WIFI_JOIN and BLE_PEER.
\* "load" covers both firmware-only USB launches (BT_MODE=load or auto).
\* Device discovery may fail in either. Both require a real USB owner.
Modes == {"probe", "usb", "load", "h4"}
Direct == {"probe", "usb"}
Handoff == {"usb", "load"}
SystemModes == {"load", "h4"}
Goals(m) == CASE m \in Direct -> {"scan", "peer", "online", "full"}
              [] m \in SystemModes -> {"system", "system-online"}
              [] OTHER -> {}
OnlineGoals == {"online", "full", "system-online"}
PeerGoals == {"peer", "full"}

BusSteps == <<"PCIe", "Rings", "Master", "WFDMA">>
Wifi == <<"WiFiScan", "WPA2", "Link", "DHCP", "Online">>
Peer == <<"ScanStopped", "Connected", "Nonce", "WriteAck", "Disconnected">>
Items(s) == {s[i] : i \in DOMAIN s}
Proof == Items(Wifi) \cup Items(Peer) \cup {"Released", "StopOK"}
Transfer == {"Handoff", "Owner"}
Stack == {"On", "Ready"}
\* Normalize the nonzero registry ID saved at WMT open to 1. The ID read
\* back on an exclusive handle can also be missing (0) or different (2).
WmtID == 1
OpenIDs == 0..2
Resume == <<"ChipOK", "LocalResetOK", "LocalVersionOK">>
H4Setup == {"WmtOK", "WmtReleased", "Reopened"} \cup Items(Resume)
\* Each pair is a forwarded host command and its matching successful
\* controller response, independent of the helper's own initial HCI setup.
Reset == <<"Reset", "ResetOK">>        \* 0x0c03
Version == <<"Version", "VersionOK">>  \* 0x1001
Duplex == Items(Reset) \cup Items(Version)
Relay == Duplex \cup {"H4Start", "Drained", "SerialClosed"}
SerialDone == {"None", "Closed", "Unconfirmed"}
Receipts == Proof \cup Transfer \cup Stack \cup H4Setup \cup Relay \cup {"NoPeer", "ExitOK"}

Drain == {"Idle", "MasterOff"}
Returned == {"Skipped", "Stopped", "Failed", "Timeout"}
Faults == {"PCIeLost", "USBDetached", "LinkLost", "IOError", "WmtFailed",
           "USBCloseFailed", "HandoffFailed", "OwnerLost", "ProfilerFailed", "StackFailed",
           "ReopenFailed", "ResumeFailed", "H4Failed", "SerialCloseFailed", "ExitFailed"}

VARIABLES mode, run, phase, pool, bus, port, bt, openedID, serial, seen, fault, stop, ack, usb, verdict
devices == <<pool, bus, port, bt, openedID, serial>>
result == <<fault, stop, ack, usb, verdict>>
vars == <<mode, run, phase, devices, seen, result>>
Good == run \in Goals(mode)
Active == phase = "Open" /\ run # "UART" /\ fault = "None"
passed == verdict # {}
Helper == IF mode \in Direct THEN "Probe" ELSE "WMT"

Init ==
    /\ mode \in Modes \cup {"off"}
    /\ run \in IF mode = "off" THEN {"UART"} ELSE Goals(mode) \cup {"Race"}
    /\ phase = "Boot" /\ pool = "None" /\ bus = "Off" /\ port = {}
    /\ bt = {} /\ openedID = 0 /\ serial = "None" /\ seen = {} /\ fault = "None"
    /\ stop = "None" /\ ack = {} /\ usb = "None" /\ verdict = {}

\* Low32 represents the entire reserved, mapped 4 MiB at 16 KiB alignment
\* within [2 GiB, 4 GiB). The reservation lasts for the boot. USB can work
\* independently when XNU has no suitable run or the mapping check fails.
Reserve ==
    /\ phase = "Boot" /\ phase' = "Open"
    /\ pool' \in CASE run = "UART" -> {"None"}
                   [] Good -> {"Low32"}
                   [] OTHER -> {"None", "Invalid", "Low32"}
    /\ port' = IF run = "UART" THEN {"UART"} ELSE {}
    /\ UNCHANGED <<bus, bt, openedID, serial, seen, result>>

StartBus ==
    /\ pool = "Low32"
    /\ \E i \in DOMAIN BusSteps :
         /\ bus = (IF i = 1 THEN "Off" ELSE BusSteps[i-1])
         /\ bus' = BusSteps[i]
    /\ UNCHANGED <<port, seen>>

\* WPA2 includes PTK and an authorized port. Link is active MT7925 transport.
\* Online includes same-path IPv4, DNS, HTTP content and TX/RX progress.
\* WriteAck is the ATT response to the same handle and nonce. Disconnected
\* is an orderly peer disconnect, distinct from loss of USB interface 0.
Observe(steps) ==
    \E i \in DOMAIN steps :
        /\ steps[i] \notin seen
        /\ \A j \in 1..(i-1) : steps[j] \in seen
        /\ seen' = seen \cup {steps[i]}

Network ==
    /\ UNCHANGED <<bt, openedID, serial>>
    /\ \/ StartBus
       \/ /\ bus = "WFDMA" /\ port = {} /\ port' = port \cup {"WiFi"}
          /\ UNCHANGED <<bus, seen>>
       \/ /\ port = {"WiFi"} /\ Observe(Wifi)
          /\ (Good /\ run \notin OnlineGoals => "WiFiScan" \notin seen)
          /\ UNCHANGED <<bus, port>>

\* A clean -ENOENT can release the probe after stopping discovery. Once
\* connected, successful release requires the complete ATT exchange.
ProbeDone ==
    /\ "ScanStopped" \in seen
    /\ ("Disconnected" \in seen \/ ("Connected" \notin seen /\ run \notin PeerGoals))

CanClose ==
    \/ bt = {"Probe"} /\ ProbeDone
    \/ mode = "load" /\ bt = {"WMT"} /\ "WmtOK" \in seen
    \/ bt = {"H4"} /\ serial = "Closed"

CanReleaseWmt == mode = "h4" /\ bt = {"WMT"} /\ "WmtOK" \in seen
CanReopen == mode = "h4" /\ bt = {} /\ "WmtReleased" \in seen /\ "Reopened" \notin seen

\* WmtOK is a validated EP0 function response (including warm ON_DONE).
\* WmtReleased is the intermediate reader stop and close for H4 only.
\* Released records the helper's final successful USB close.
\* Publishing that ID and actually observing bluetoothd ownership are
\* separate events. An already claimed interface needs no republication.
USBSession ==
    /\ UNCHANGED <<openedID, serial>>
    /\ \/ /\ bt = {} /\ seen \cap {"WmtReleased", "Released"} = {}
          /\ bt' = bt \cup {Helper} /\ UNCHANGED seen
       \/ /\ bt = {"Probe"} /\ Observe(Peer)
          /\ (Good /\ run \notin PeerGoals => "ScanStopped" \notin seen)
          /\ UNCHANGED bt
       \/ /\ bt = {"WMT"} /\ Observe(<<"WmtOK">>) /\ UNCHANGED bt
       \/ /\ CanReleaseWmt /\ bt' = {} /\ seen' = seen \cup {"WmtReleased"}
       \/ /\ CanClose /\ bt' = {}
          /\ seen' = IF bt = {"Probe"} /\ "Connected" \notin seen
                     THEN seen \cup {"Released", "NoPeer"} ELSE seen \cup {"Released"}
       \/ /\ mode \in Handoff /\ bt = {} /\ "Released" \in seen
          /\ Observe(<<"Handoff">>) /\ UNCHANGED bt
       \/ /\ mode \in Handoff /\ bt = {} /\ "Handoff" \in seen
          /\ bt' = bt \cup {"System"} /\ seen' = seen \cup {"Owner"}

\* A missing device, a pre-open ID mismatch or a busy interface can fail
\* in the empty gap. Opening owns a provisional handle until the second
\* ID check, HCI descriptor, pipes and fresh reader all succeed or unwind.
ReopenH4 ==
    /\ UNCHANGED serial
    /\ \/ /\ CanReopen /\ bt' = bt \cup {"Opening"} /\ UNCHANGED seen
          /\ openedID' \in IF Good THEN {WmtID} ELSE OpenIDs
       \/ /\ bt = {"Opening"} /\ openedID = WmtID /\ UNCHANGED openedID
          /\ bt' = {"H4"} /\ seen' = seen \cup {"Reopened"}

\* Resume re-identifies MT7925, completes a local HCI Reset and checks
\* the post-reset version (HCI 13, vendor 70) on the new reader.
\* cu.BLTH may be waiting for q8b-bth4 or open after it. Live means
\* both ends are connected. The first host frame drains stale USB input
\* before forwarding. A clean pump deadline can succeed with zero commands.
H4Session ==
    /\ mode = "h4" /\ UNCHANGED <<bt, openedID>>
    /\ \/ /\ bt = {"H4"} /\ Observe(Resume) /\ UNCHANGED serial
       \/ /\ serial = "None" /\ serial' = "Waiting" /\ UNCHANGED seen
       \/ /\ bt = {"H4"} /\ H4Setup \subseteq seen /\ serial \in {"None", "Waiting"}
          /\ serial' = IF serial = "Waiting" THEN "Live" ELSE "Backend"
          /\ seen' = seen \cup {"H4Start"}
       \/ /\ serial = "Backend" /\ serial' = "Live" /\ UNCHANGED seen
       \/ /\ serial = "Live" /\ (Observe(Reset) \/ Observe(Version)) /\ UNCHANGED serial
       \/ /\ serial \in {"Backend", "Live"} /\ (run = "Race" \/ "On" \in seen)
          /\ serial' = "Drained" /\ seen' = seen \cup {"Drained"}

\* On is system_profiler controller=1 on=1 off=0 on the correct transport,
\* USB with owner=1 or UART with owner=0. Ready requires valid physical
\* stack logs for the same trial and transport, without a startup failure.
CanProfile ==
    \/ mode = "load" /\ bt = {"System"}
    \/ mode = "h4" /\ serial = "Live" /\ Duplex \subseteq seen

SystemObservation ==
    /\ UNCHANGED <<bt, openedID, serial>>
    /\ \/ CanProfile /\ Observe(<<"On">>)
       \* The observer can finish reading the stack log after pump return.
       \/ "On" \in seen /\ Observe(<<"Ready">>)

\* The desired good run waits for both workers. In Race the helper may
\* exit successfully without a system observation or a working H4 peer.
\* ExitOK includes joining started observers and a matching helper exit
\* (3 for a clean -ENOENT, 0 otherwise).
WorkersDone ==
    /\ (IF run \in OnlineGoals THEN "Online" ELSE "WiFiScan") \in seen
    /\ CASE mode = "probe" -> "Released" \in seen
         [] mode = "usb" -> "Owner" \in seen
         [] mode = "load" -> "Ready" \in seen
         [] OTHER -> "Released" \in seen /\ "Ready" \in seen

Bluetooth ==
    /\ UNCHANGED <<bus, port>>
    /\ \/ USBSession
       \/ ReopenH4
       \/ H4Session
       \/ SystemObservation
       \/ /\ "Released" \in seen /\ (run = "Race" \/ WorkersDone)
          /\ seen' = seen \cup {"ExitOK"} /\ UNCHANGED <<bt, openedID, serial>>

Operate ==
    /\ Active /\ "ExitOK" \notin seen
    /\ UNCHANGED <<phase, pool, result>>
    /\ Network \/ Bluetooth

\* Latch the first observed failure even between stop request and return.
\* Keep old receipts. A fault stops qualifying I/O, not mandatory cleanup.
RecordFault ==
    /\ run = "Race" /\ fault = "None" /\ (phase = "Open" \/ stop = "Requested")
    /\ \/ fault' = "IOError"
       \/ fault' = "PCIeLost" /\ bus # "Off"
       \/ fault' = "LinkLost" /\ "Link" \in seen
       \/ fault' = "USBDetached" /\ (bt # {} \/ "WmtReleased" \in seen \/ "Released" \in seen)
       \/ fault' = "WmtFailed" /\ bt = {"WMT"} /\ "WmtOK" \notin seen
       \/ fault' = "USBCloseFailed" /\ (CanClose \/ CanReleaseWmt)
       \/ fault' = "ReopenFailed" /\ (CanReopen \/ bt = {"Opening"})
       \/ fault' = "ResumeFailed" /\ bt = {"H4"} /\ "LocalVersionOK" \notin seen
       \/ fault' = "HandoffFailed" /\ mode \in Handoff /\ "Released" \in seen /\ "Owner" \notin seen
       \/ fault' = "OwnerLost" /\ bt = {"System"}
       \/ fault' = "ProfilerFailed" /\ CanProfile /\ "On" \notin seen
       \/ fault' = "StackFailed" /\ mode \in SystemModes /\ "On" \in seen
       \/ fault' = "H4Failed" /\ (serial \in {"Waiting", "Backend", "Live"}
                                  \/ (bt = {"H4"} /\ "LocalVersionOK" \in seen /\ serial = "None"))
       \/ fault' = "ExitFailed" /\ "Released" \in seen /\ "ExitOK" \notin seen
    /\ UNCHANGED <<phase, devices, seen, stop, ack, usb, verdict>>

RequestStop ==
    /\ phase = "Open" /\ phase' = "Radio" /\ stop' = "Requested"
    /\ (Good => "ExitOK" \in seen)
    /\ UNCHANGED <<devices, seen, fault, ack, usb, verdict>>

\* A worker return can report failed quiescence. A waiter timeout says
\* nothing about worker completion. Keep uncertain ring ownership until reset.
RadioReturn ==
    /\ phase = "Radio" /\ stop = "Requested"
    /\ UNCHANGED <<phase, pool, bt, openedID, serial, fault, usb, verdict>>
    /\ \/ /\ bus = "Off" /\ stop' = "Skipped" /\ port' = {} /\ UNCHANGED <<bus, ack, seen>>
       \/ /\ run = "Race" /\ stop' = "Timeout" /\ UNCHANGED <<bus, port, ack, seen>>
       \/ /\ bus # "Off" /\ port' = {}
          /\ ack' \in CASE fault = "PCIeLost" -> {{}}
                        [] run = "Race" -> SUBSET Drain
                        [] OTHER -> {Drain}
          /\ stop' = IF ack' = Drain THEN "Stopped" ELSE "Failed"
          /\ bus' = IF stop' = "Stopped" THEN "Off" ELSE bus
          /\ seen' = IF stop' = "Stopped" /\ port = {"WiFi"} THEN seen \cup {"StopOK"} ELSE seen

\* A timed-out open or qcom_macos_bt_serial_stop wakes a waiting front end. On
\* pump return, error or cancellation, close the backend before USB. A
\* failed close still requires USB cleanup and preserves any earlier error.
CleanupH4 ==
    /\ phase \in {"Open", "Radio"} /\ mode = "h4"
    /\ UNCHANGED <<phase, pool, bus, port, bt, openedID, stop, ack, usb, verdict>>
    /\ \/ /\ serial = "Waiting" /\ ~Active /\ serial' = "None" /\ UNCHANGED <<fault, seen>>
       \/ /\ serial = "Drained" \/ (serial \in {"Backend", "Live"} /\ ~Active)
          /\ \/ /\ serial' = "Closed" /\ UNCHANGED fault
                /\ seen' = IF Active THEN seen \cup {"SerialClosed"} ELSE seen
             \/ /\ run = "Race" /\ serial' = "Unconfirmed"
                /\ fault' = IF fault = "None" THEN "SerialCloseFailed" ELSE fault
                /\ UNCHANGED seen

\* Cancellation also unwinds a provisional open. Its close can fail,
\* but never replaces an earlier error or earns a release receipt.
ReleaseBT ==
    /\ phase = "Radio" /\ bt # {} /\ serial \in SerialDone /\ bt' = {}
    /\ IF mode = "h4" /\ run = "Race" /\ fault = "None"
       THEN fault' \in {"None", "USBCloseFailed"}
       ELSE UNCHANGED fault
    /\ UNCHANGED <<phase, pool, bus, port, openedID, serial, seen, stop, ack, usb, verdict>>

\* Once the helper deadline has passed, an unfinished batch cannot be
\* replayed. Retain live ownership evidence and the kernel stop receipt.
\* Completed batches survive even a later fault to challenge stale passes.
RetiredLog ==
    IF "ExitOK" \in seen THEN seen
    ELSE seen \cap ({"StopOK"} \cup
         (IF bt = {"System"} THEN Transfer \cup {"Released", "WmtOK", "ScanStopped"} ELSE {}))

\* BootLog.clean_reboot orders calls, including after a timeout. Require
\* the H4 helper's local cleanup, then distinguish provider termination
\* from an unconfirmed return or a still-busy system USB client.
RetireUSB ==
    /\ phase = "Radio" /\ stop \in Returned /\ phase' = "USB"
    /\ serial \in SerialDone /\ (Good \/ mode = "h4" => bt = {})
    /\ usb' \in CASE bt # {} -> {"Unconfirmed", "Timeout"}
                  [] run = "Race" -> {"Stopped", "Unconfirmed", "Timeout"}
                  [] OTHER -> {"Stopped"}
    /\ seen' = RetiredLog
    /\ UNCHANGED <<devices, fault, stop, ack, verdict>>

RequestGPU ==
    /\ phase = "USB" /\ phase' = "GPU" /\ UNCHANGED <<devices, seen, result>>

QualifiesSetup(log) ==
    /\ (mode \in SystemModes => "WmtOK" \in log)
    /\ (mode = "h4" => {"WmtReleased", "Reopened", "ChipOK", "LocalResetOK", "LocalVersionOK"} \subseteq log)

QualifiesBT(goal, log) ==
    /\ {"Released", "ExitOK"} \subseteq log
    /\ (mode \in Direct =>
          /\ "ScanStopped" \in log
          /\ \/ "NoPeer" \in log /\ goal \notin PeerGoals
             \/ {"Connected", "Nonce", "WriteAck", "Disconnected"} \subseteq log)
    /\ (mode \in Handoff => {"Handoff", "Owner"} \subseteq log)
    /\ (mode \in SystemModes => {"On", "Ready"} \subseteq log)
    /\ (mode = "h4" => {"H4Start", "Reset", "ResetOK", "Version", "VersionOK",
                         "Drained", "SerialClosed"} \subseteq log)

QualifiesWifi(goal, log) ==
    /\ {"WiFiScan", "StopOK"} \subseteq log
    /\ (goal \in OnlineGoals => {"WPA2", "Link", "DHCP", "Online"} \subseteq log)

\* Setup is independent of the goal. Evaluate every subset of its receipts
\* and of the remaining BT log separately, then cross their outcomes with
\* every network subset. A pass with either BT family truncated still
\* exposes the missing proof to Acceptance.
Replay ==
    LET net == seen \cap (Items(Wifi) \cup {"StopOK"})
        setup == seen \cap H4Setup
        radio == seen \ (net \cup setup)
        lose == run = "Race" /\ {"ExitOK", "StopOK", "WiFiScan"} \subseteq seen
        starts == { [complete |-> rows = setup, valid |-> QualifiesSetup(rows)]
                     : rows \in IF lose THEN SUBSET setup ELSE {setup} }
        reports == { [complete |-> rows = radio,
                      eligible |-> {g \in Goals(mode) : QualifiesBT(g, rows)}]
                      : rows \in IF lose THEN SUBSET radio ELSE {radio} }
    IN \E start \in starts, report \in reports, rows \in IF lose THEN SUBSET net ELSE {net} :
          /\ seen' = IF start.complete /\ report.complete THEN rows \cup setup \cup radio ELSE rows
          /\ verdict' = {g \in report.eligible : start.valid /\ QualifiesWifi(g, rows)}

Reboot ==
    /\ phase = "GPU" /\ phase' = "Reboot"
    /\ IF fault = "None" /\ stop = "Stopped" /\ usb = "Stopped" THEN Replay
       ELSE verdict' = {} /\ UNCHANGED seen
    /\ UNCHANGED <<devices, fault, stop, ack, usb>>

Next ==
    /\ UNCHANGED <<mode, run>>
    /\ (Reserve \/ Operate \/ RecordFault \/ RequestStop \/ RadioReturn \/ CleanupH4
        \/ ReleaseBT \/ RetireUSB \/ RequestGPU \/ Reboot \/ (phase = "Reboot" /\ UNCHANGED vars))
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
    /\ mode \in Modes \cup {"off"} /\ run \in Goals(mode) \cup {"Race", "UART"}
    /\ (mode = "off" <=> run = "UART")
    /\ phase \in {"Boot", "Open", "Radio", "USB", "GPU", "Reboot"}
    /\ pool \in {"None", "Invalid", "Low32"} /\ bus \in Items(BusSteps) \cup {"Off"}
    /\ port \subseteq {"WiFi", "UART"} /\ bt \subseteq {"Probe", "WMT", "Opening", "H4", "System"}
    /\ openedID \in OpenIDs
    /\ serial \in SerialDone \cup {"Waiting", "Backend", "Live", "Drained"}
    /\ seen \subseteq Receipts /\ fault \in Faults \cup {"None"} /\ ack \subseteq Drain
    /\ stop \in Returned \cup {"None", "Requested"} /\ usb \in {"None", "Stopped", "Timeout", "Unconfirmed"}
    /\ verdict \subseteq Goals(mode)

Ownership ==
    /\ Cardinality(port) <= 1 /\ Cardinality(bt) <= 1
    /\ ("UART" \in port => run = "UART")
    /\ ("WiFi" \in port => run # "UART" /\ bus = "WFDMA")
    /\ (bt \cap {"Probe", "WMT"} # {} =>
          mode \in Modes /\ bt = {Helper} /\ seen \cap {"WmtReleased", "Released"} = {})
    /\ (bt \cap {"Opening", "H4"} # {} =>
          mode = "h4" /\ {"WmtOK", "WmtReleased"} \subseteq seen /\ "Released" \notin seen)
    /\ (bt = {"Opening"} => "Reopened" \notin seen)
    /\ (bt = {"H4"} => openedID = WmtID /\ "Reopened" \in seen)
    /\ ("System" \in bt =>
          /\ mode \in Handoff /\ {"Released", "Handoff", "Owner"} \subseteq seen
          /\ (IF mode = "usb" THEN "ScanStopped" ELSE "WmtOK") \in seen)
    /\ (serial # "None" => mode = "h4")
    /\ (serial \in {"Backend", "Live", "Drained"} => bt = {"H4"} /\ "H4Start" \in seen)
    /\ (mode \in SystemModes => seen \cap (Items(Peer) \cup {"NoPeer"}) = {})
    /\ ("NoPeer" \in seen => seen \cap Items(Peer) = {"ScanStopped"})
    /\ (mode \notin Handoff => seen \cap Transfer = {})
    /\ (mode \notin SystemModes => seen \cap Stack = {})
    /\ (mode \notin SystemModes => "WmtOK" \notin seen)
    /\ (mode # "h4" => openedID = 0 /\ seen \cap (H4Setup \cup Relay) \subseteq {"WmtOK"})

H4Safety ==
    mode = "h4" =>
        /\ ("WmtReleased" \in seen => "WmtOK" \in seen)
        /\ ("Reopened" \in seen => openedID = WmtID /\ "WmtReleased" \in seen)
        /\ (seen \cap Items(Resume) # {} => "Reopened" \in seen)
        /\ ("H4Start" \in seen => H4Setup \subseteq seen)
        /\ ("H4Start" \notin seen =>
              seen \cap (Relay \cup Stack \cup {"Released", "ExitOK"}) = {} /\ ~passed)
        /\ ("Released" \in seen => {"Drained", "SerialClosed"} \subseteq seen /\ bt = {})
        /\ (phase \in {"USB", "GPU", "Reboot"} => bt = {} /\ serial \in SerialDone)

FailClosed ==
    /\ (bus # "Off" => pool = "Low32")
    /\ (fault # "None" => ~passed)
    /\ (fault = "PCIeLost" => bus # "Off" /\ ack = {})
    /\ (stop = "Requested" => phase = "Radio" /\ ack = {})
    /\ (stop = "Skipped" => bus = "Off" /\ ack = {})
    /\ (stop = "Timeout" => ack = {} /\ "StopOK" \notin seen)
    /\ (stop = "Failed" => ack # Drain /\ bus # "Off")
    /\ (stop = "Stopped" => ack = Drain /\ bus = "Off" /\ port = {})
    /\ ("StopOK" \in seen => stop = "Stopped")
    /\ (usb = "Stopped" => bt = {})
    /\ (usb \in {"Unconfirmed", "Timeout"} => ~passed)
    /\ (fault = "WmtFailed" => seen \cap (Transfer \cup {"WmtOK", "Released"}) = {})
    /\ (fault = "USBCloseFailed" => seen \cap (Transfer \cup {"Released"}) = {})
    /\ (fault = "ReopenFailed" => seen \cap {"Reopened", "H4Start", "Released", "ExitOK"} = {})
    /\ (fault = "ResumeFailed" => seen \cap {"LocalVersionOK", "H4Start", "Released", "ExitOK"} = {})
    /\ (fault = "HandoffFailed" => "Owner" \notin seen /\ bt = {})
    /\ (fault = "ProfilerFailed" => seen \cap Stack = {})
    /\ (fault = "H4Failed" => seen \cap {"Drained", "SerialClosed", "Released"} = {})
    /\ (serial = "Unconfirmed" => fault # "None" /\ seen \cap {"SerialClosed", "Released", "ExitOK"} = {})
    /\ (fault = "SerialCloseFailed" => serial = "Unconfirmed")
    /\ (fault = "ExitFailed" => "ExitOK" \notin seen)

Acceptance ==
    passed =>
        /\ phase = "Reboot" /\ run # "UART" /\ fault = "None"
        /\ stop = "Stopped" /\ usb = "Stopped" /\ port = {} /\ bt = {}
        /\ {"WiFiScan", "Released", "StopOK", "ExitOK"} \subseteq seen
        /\ (verdict \cap OnlineGoals # {} => Items(Wifi) \subseteq seen)
        /\ (verdict \cap PeerGoals # {} => Items(Peer) \subseteq seen)
        /\ ("full" \in verdict => mode \in Direct /\ Proof \subseteq seen)
        /\ (mode \in Direct => Items(Peer) \subseteq seen \/ {"ScanStopped", "NoPeer"} \subseteq seen)
        /\ (mode \in Handoff => Transfer \subseteq seen)
        /\ (mode \in SystemModes => Stack \subseteq seen)
        /\ (mode = "load" => "WmtOK" \in seen)
        /\ (mode = "h4" => H4Setup \cup Relay \subseteq seen /\ openedID = WmtID /\ serial = "Closed")

Order ==
    [][ /\ (phase # "Boot" => UNCHANGED pool)
        /\ (bus' # bus /\ bus' # "Off" => phase = "Open" /\ pool = "Low32" /\ fault = "None")
        /\ (bus' = "Rings" /\ bus # bus' => bus = "PCIe")
        /\ (bus' = "Master" /\ bus # bus' => bus = "Rings")
        /\ (bus' = "WFDMA" /\ bus # bus' => bus = "Master")
        /\ (bus # "Off" /\ bus' = "Off" => stop = "Requested" /\ ack' = Drain)
        /\ ("Link" \in seen' \ seen => port = {"WiFi"} /\ "WPA2" \in seen)
        /\ ("DHCP" \in seen' \ seen => "Link" \in seen)
        /\ ("Online" \in seen' \ seen => "DHCP" \in seen)
        /\ ("WriteAck" \in seen' \ seen => bt = {"Probe"} /\ "Nonce" \in seen)
        /\ ("Disconnected" \in seen' \ seen => "WriteAck" \in seen)
        /\ (fault # "None" => UNCHANGED fault)
        /\ (phase \notin {"Open", "Boot"} \/ fault' # "None" \/ "ExitOK" \in seen =>
              bt' \subseteq bt /\ port' \subseteq port /\ seen' \ seen \subseteq {"StopOK"})
        /\ (stop' \in Returned /\ stop' # stop => stop = "Requested")
        /\ (stop' = "Timeout" => UNCHANGED <<bus, port>>)
        /\ (phase' = "USB" /\ phase # phase' => phase = "Radio" /\ stop \in Returned)
        /\ (phase' = "GPU" /\ phase # phase' => phase = "USB" /\ usb # "None")
        /\ (phase' = "Reboot" /\ phase # phase' => phase = "GPU")
      ]_vars

USBOrder ==
    [][ /\ ("WmtOK" \in seen' \ seen => bt = {"WMT"})
        /\ ("ScanStopped" \in seen' \ seen => bt = {"Probe"})
        /\ ("Released" \in seen' \ seen =>
              /\ bt' = {} /\ Active
              /\ CASE mode \in Direct -> bt = {"Probe"} /\ "ScanStopped" \in seen
                                           /\ ("Connected" \in seen => "Disconnected" \in seen)
                   [] mode = "load" -> bt = {"WMT"} /\ "WmtOK" \in seen
                   [] OTHER -> bt = {"H4"} /\ serial = "Closed" /\ "SerialClosed" \in seen)
        /\ ("Handoff" \in seen' \ seen => mode \in Handoff /\ bt = {} /\ "Released" \in seen)
        /\ ("System" \in bt' \ bt => bt = {} /\ {"Released", "Handoff"} \subseteq seen /\ Active)
        /\ ("Owner" \in seen' \ seen => bt' = {"System"})
        /\ ("On" \in seen' \ seen =>
              \/ mode = "load" /\ bt = {"System"} /\ "Owner" \in seen
              \/ mode = "h4" /\ serial = "Live" /\ Duplex \subseteq seen)
        /\ ("Ready" \in seen' \ seen => "On" \in seen /\ mode \in SystemModes)
        /\ ("ExitOK" \in seen' \ seen => "Released" \in seen /\ bt \subseteq {"System"})
      ]_vars

H4Order ==
    [][ /\ ("WmtReleased" \in seen' \ seen =>
              Active /\ mode = "h4" /\ bt = {"WMT"} /\ "WmtOK" \in seen /\ bt' = {})
        /\ ("Opening" \in bt' \ bt =>
              Active /\ bt = {} /\ "WmtReleased" \in seen /\ "Reopened" \notin seen)
        /\ ("Opening" \notin bt' \ bt => UNCHANGED openedID)
        /\ ("H4" \in bt' \ bt <=> "Reopened" \in seen' \ seen)
        /\ ("Reopened" \in seen' \ seen =>
              Active /\ bt = {"Opening"} /\ openedID = WmtID /\ bt' = {"H4"})
        /\ ((seen' \ seen) \cap Items(Resume) # {} =>
              Active /\ bt = {"H4"} /\ "Reopened" \in seen /\ serial \in {"None", "Waiting"})
        /\ ("LocalResetOK" \in seen' \ seen => "ChipOK" \in seen)
        /\ ("LocalVersionOK" \in seen' \ seen => "LocalResetOK" \in seen)
        /\ ("H4Start" \in seen' \ seen =>
              /\ Active /\ bt = {"H4"} /\ openedID = WmtID /\ H4Setup \subseteq seen
              /\ serial \in {"None", "Waiting"} /\ serial' \in {"Backend", "Live"})
        /\ (serial' = "Live" /\ serial # serial' => serial \in {"Waiting", "Backend"} /\ Active)
        /\ ((seen' \ seen) \cap Duplex # {} => serial = "Live" /\ bt = {"H4"} /\ "H4Start" \in seen)
        /\ ("ResetOK" \in seen' \ seen => "Reset" \in seen)
        /\ ("VersionOK" \in seen' \ seen => "Version" \in seen)
        /\ ("Drained" \in seen' \ seen => serial \in {"Backend", "Live"} /\ serial' = "Drained")
        /\ ("SerialClosed" \in seen' \ seen => "Drained" \in seen /\ serial' = "Closed")
        /\ (serial \in {"Backend", "Live", "Drained"} /\ serial' \in SerialDone =>
              serial' # "None" /\ bt' = {"H4"} /\ (serial = "Drained" \/ ~Active))
        /\ ("H4" \in bt \ bt' => serial \in SerialDone)
      ]_vars

\* Executable checks keep the adverse branches and their competitors live.
RaceCoverage ==
    run = "Race" =>
      /\ (phase = "Open" /\ fault = "None" =>
            /\ ENABLED (Next /\ stop' = "Requested")
            /\ ENABLED (Next /\ fault' = "IOError")
            /\ (bus # "Off" => ENABLED (Next /\ fault' = "PCIeLost"))
            /\ ("Link" \in seen => ENABLED (Next /\ fault' = "LinkLost"))
            /\ (bt # {} \/ "WmtReleased" \in seen \/ "Released" \in seen =>
                  ENABLED (Next /\ fault' = "USBDetached"))
            /\ (bt = {"Probe"} /\ seen \cap Items(Peer) = {"ScanStopped"} =>
                  ENABLED (Next /\ "Released" \in seen'))
            /\ (CanClose \/ CanReleaseWmt => ENABLED (Next /\ fault' = "USBCloseFailed"))
            /\ (bt = {"System"} => ENABLED (Next /\ fault' = "OwnerLost"))
            /\ ("On" \in seen => ENABLED (Next /\ fault' = "StackFailed")))
      /\ (stop = "Requested" =>
            /\ ENABLED (Next /\ stop' = "Timeout")
            /\ (bus # "Off" /\ fault # "PCIeLost" =>
                  \A a \in SUBSET Drain : ENABLED (Next /\ stop' \in {"Stopped", "Failed"} /\ ack' = a)))

ReopenCoverage ==
    run = "Race" /\ mode = "h4" =>
        /\ (Active /\ "ExitOK" \notin seen =>
              /\ (CanReleaseWmt => ENABLED (Next /\ bt' = {} /\ "WmtReleased" \in seen'))
              /\ (CanReopen =>
                    \A id \in OpenIDs : ENABLED (Next /\ bt' = {"Opening"} /\ openedID' = id))
              /\ (CanReopen \/ bt = {"Opening"} => ENABLED (Next /\ fault' = "ReopenFailed"))
              /\ (bt = {"Opening"} => (openedID = WmtID <=> ENABLED (Next /\ "Reopened" \in seen')))
              /\ (bt = {"H4"} /\ "LocalVersionOK" \notin seen =>
                    /\ ENABLED (Next /\ (seen' \ seen) \cap Items(Resume) # {})
                    /\ ENABLED (Next /\ fault' = "ResumeFailed")))
        /\ (phase = "Radio" /\ bt # {} /\ serial \in SerialDone /\ fault = "None" =>
              /\ ENABLED (Next /\ bt' = {} /\ fault' = "None")
              /\ ENABLED (Next /\ bt' = {} /\ fault' = "USBCloseFailed"))

SessionCoverage ==
    run = "Race" /\ Active /\ "ExitOK" \notin seen =>
        /\ (bt = {} /\ seen \cap {"WmtReleased", "Released"} = {} => ENABLED (Next /\ bt' = {Helper}))
        /\ (CanClose => ENABLED (Next /\ "Released" \in seen'))
        /\ (bt = {"WMT"} /\ "WmtOK" \notin seen =>
              /\ ENABLED (Next /\ "WmtOK" \in seen')
              /\ ENABLED (Next /\ fault' = "WmtFailed"))
        /\ (mode \in Handoff /\ "Released" \in seen /\ bt = {} =>
              /\ ENABLED (Next /\ fault' = "HandoffFailed")
              /\ (IF "Handoff" \in seen THEN ENABLED (Next /\ bt' = {"System"})
                  ELSE ENABLED (Next /\ "Handoff" \in seen')))
        /\ (CanProfile /\ "On" \notin seen =>
              /\ ENABLED (Next /\ "On" \in seen')
              /\ ENABLED (Next /\ fault' = "ProfilerFailed"))
        /\ ("On" \in seen /\ "Ready" \notin seen => ENABLED (Next /\ "Ready" \in seen'))
        /\ (mode = "h4" /\ serial = "None" =>
              /\ ENABLED (Next /\ serial' = "Waiting")
              /\ (bt = {"H4"} /\ "LocalVersionOK" \in seen => ENABLED (Next /\ serial' = "Backend")))
        /\ (serial = "Waiting" =>
              /\ ENABLED (Next /\ fault' = "H4Failed")
              /\ (bt = {"H4"} /\ "LocalVersionOK" \in seen => ENABLED (Next /\ serial' = "Live")))
        /\ (serial = "Backend" =>
              /\ ENABLED (Next /\ serial' = "Live")
              /\ ENABLED (Next /\ serial' = "Drained"))
        /\ (serial = "Live" =>
              /\ ENABLED (Next /\ fault' = "H4Failed")
              /\ ENABLED (Next /\ serial' = "Drained")
              /\ \A pair \in {Reset, Version} :
                    (pair[2] \notin seen =>
                         ENABLED (Next /\ (seen' \ seen) \cap Items(pair) # {})))
        /\ (serial = "Drained" =>
              /\ ENABLED (Next /\ fault' = "SerialCloseFailed")
              /\ ENABLED (Next /\ "SerialClosed" \in seen'))
        /\ ("Released" \in seen =>
              /\ ENABLED (Next /\ "ExitOK" \in seen')
              /\ ENABLED (Next /\ fault' = "ExitFailed"))

\* The trial deadlines bound the retries inside each action. Weak fairness
\* of Next rules out infinite stutter while there is still work to do.
Resolves == <>(phase = "Reboot" /\ (Good => run \in verdict))
Cleanup ==
    <>(phase = "Reboot" /\ serial \in SerialDone /\ (mode = "h4" => bt = {})
       /\ (bt # {} => usb \in {"Timeout", "Unconfirmed"} /\ ~passed)
       /\ (fault # "None" => ~passed))
=============================================================================
