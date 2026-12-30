--------------------------- MODULE BenchTrialCycle ---------------------------
EXTENDS Naturals

\* One trial under trial_lock. A fault names one injected outcome.
\* USB disappearance, the tagged stop result and UEFI are separate inputs.
Preflight == {"Qemu", "Board", "Digest"}
BindingErrors == {"OldTag", "ChangedPayload", "ChangedBoard", "BadDigest"}
LinkErrors == {"NoReady", "OldReady"}
OfflineErrors == {"AdbUnknown", "AdbPresent", "UsbReturned"}
MissingEvidence == {"UsbStuck", "EarlyLine", "NoStop", "NoTerminal"}
RecoveryErrors == {"OldBoot", "BadCapture", "OldLive", "GoalFailed"}
StopResults == {"Stopped", "StopFailed"}
Finished == {"Checked", "Held", "Failed", "Passed"}

VARIABLES fault, failAt, phase, seen, checks, cycles
vars == <<fault, failAt, phase, seen, checks, cycles>>

Init ==
    /\ fault \in {"None", "PreflightOnly", "Qemu", "Board", "Digest",
                  "WrongRequest", "TimerFailed"}
                 \cup BindingErrors \cup LinkErrors \cup MissingEvidence
                 \cup OfflineErrors \cup RecoveryErrors
    /\ failAt \in IF fault \in OfflineErrors THEN {1, 2} ELSE {0}
    /\ phase = "Prepare" /\ seen = {} /\ checks = 0 /\ cycles = 0

Move(to, evidence) ==
    /\ phase' = to /\ seen' = seen \cup evidence
    /\ UNCHANGED <<checks, cycles>>

Hold == Move("Held", {})

\* QEMU may finish on either side of both board operations.
Jobs == IF fault = "PreflightOnly" THEN {"Qemu", "Board"} ELSE Preflight
Prepare ==
    /\ phase = "Prepare"
    /\ \/ \E job \in Jobs \ seen :
              /\ job # "Digest" \/ "Board" \in seen
              /\ IF job = fault THEN Hold ELSE Move("Prepare", {job})
       \/ /\ Jobs \subseteq seen
          /\ IF fault = "PreflightOnly" THEN Move("Checked", {})
             ELSE IF fault \in BindingErrors THEN Hold ELSE Move("Link", {"Bound"})

Arm ==
    \/ /\ phase = "Link"
       /\ IF fault \in LinkErrors THEN Hold ELSE Move("Publish", {"Ready"})
    \/ /\ phase = "Publish" /\ Move("Request", {"Published"})
    \/ /\ phase = "Request"
       /\ IF fault \in {"WrongRequest", "TimerFailed"} THEN Hold
          ELSE Move("Watch", {"Timer"})

StopReported == seen \cap StopResults # {}
Quiet == {"PowerDown", "UsbGone"} \subseteq seen

\* systemd-run continues after ADB disconnect. Either tagged service result
\* permits a subsequent kernel line. A line seen too early is never reused.
Observe ==
    /\ phase = "Watch"
    /\ \/ /\ "UsbGone" \notin seen /\ fault # "UsbStuck"
          /\ Move("Watch", {"UsbGone"})
       \/ /\ fault \in {"EarlyLine", "NoStop"} /\ "Early" \notin seen
          /\ Move("Watch", {"Early"})
       \/ /\ ~StopReported /\ fault # "NoStop"
          /\ (fault # "EarlyLine" \/ "Early" \in seen)
          /\ \E result \in StopResults : Move("Watch", {result})
       \/ /\ StopReported /\ "PowerDown" \notin seen /\ fault \notin {"EarlyLine", "NoTerminal"}
          /\ Move("Watch", {"PowerDown"})
       \/ /\ fault \in MissingEvidence
          /\ IF fault = "NoStop" THEN "Early" \in seen ELSE StopReported
          /\ ("UsbGone" \in seen \/ "PowerDown" \in seen) /\ Hold

\* A restart can race the host's USB observation, the stable wait or the
\* final decision. Each offline check needs both a good ADB list and empty USB.
Restart ==
    /\ phase \in {"Watch", "Stable", "Decide"}
    /\ "PowerDown" \in seen /\ "UEFI" \notin seen
    /\ Move(phase, {"UEFI"})

Offline ==
    /\ Quiet /\ phase \in {"Watch", "Stable"} /\ "UEFI" \notin seen
    /\ IF failAt = checks + 1 THEN Hold
       ELSE /\ checks' = checks + 1 /\ UNCHANGED <<seen, cycles>>
            /\ phase' = IF phase = "Watch" THEN "Stable" ELSE "Decide"

Recover ==
    /\ Quiet
    /\ \/ /\ phase \in {"Watch", "Stable", "Decide"} /\ "UEFI" \in seen
          /\ Move("Recover", {})
       \/ /\ phase = "Decide" /\ "UEFI" \notin seen
          /\ phase' = "Recover" /\ cycles' = cycles + 1 /\ UNCHANGED <<seen, checks>>

Verify ==
    \/ /\ phase = "Recover"
       /\ IF fault \in {"OldBoot", "BadCapture"} THEN Move("Failed", {})
          ELSE Move("Verify", {"Recovered"})
    \/ /\ phase = "Verify"
       /\ IF fault \in {"OldLive", "GoalFailed"} THEN Move("Failed", {})
          ELSE Move("Passed", {"Live", "Verified"})

Next ==
    /\ UNCHANGED <<fault, failAt>>
    /\ (Prepare \/ Arm \/ Observe \/ Restart \/ Offline \/ Recover \/ Verify
        \/ (phase \in Finished /\ UNCHANGED vars))

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

Publication ==
    /\ ("Digest" \in seen => "Board" \in seen)
    /\ ("Published" \in seen =>
          /\ Preflight \cup {"Bound", "Ready"} \subseteq seen
          /\ fault \notin Preflight \cup BindingErrors \cup LinkErrors \cup {"PreflightOnly"})
    /\ ("Timer" \in seen => "Published" \in seen /\ fault \notin {"WrongRequest", "TimerFailed"})
    /\ ("PowerDown" \in seen => StopReported /\ "Timer" \in seen /\ "Early" \notin seen)

Supply ==
    /\ checks \in 0..2 /\ cycles \in 0..1
    /\ (checks > 0 => Quiet /\ "Timer" \in seen /\ fault \notin MissingEvidence)
    /\ (phase = "Stable" => checks = 1)
    /\ (phase = "Held" \/ "UEFI" \in seen => cycles = 0)
    /\ (cycles = 1 => Quiet /\ checks = 2 /\ fault \notin OfflineErrors)
    /\ (phase \in {"Recover", "Verify", "Passed", "Failed"} =>
          Quiet /\ (cycles = 1 \/ "UEFI" \in seen))

Acceptance ==
    /\ (phase = "Passed" =>
          /\ {"Published", "Timer", "Recovered", "Live", "Verified"} \subseteq seen
          /\ fault \notin RecoveryErrors)
    /\ (phase = "Checked" => fault = "PreflightOnly" /\ seen = {"Qemu", "Board"})

\* Keep the race reachable even if a later edit removes one of its branches.
Choices ==
    /\ (phase = "Prepare" /\ fault = "None" =>
          \A job \in Preflight \ seen :
              (job # "Digest" \/ "Board" \in seen) => ENABLED (Next /\ job \in seen'))
    /\ (phase = "Watch" /\ fault = "None" /\ ~Quiet =>
          /\ (~StopReported => \A result \in StopResults : ENABLED (Next /\ result \in seen'))
          /\ ("UsbGone" \notin seen => ENABLED (Next /\ "UsbGone" \in seen'))
          /\ (StopReported /\ "PowerDown" \notin seen => ENABLED (Next /\ "PowerDown" \in seen')))
    /\ (phase = "Watch" /\ Quiet /\ fault = "None" /\ "UEFI" \notin seen =>
          ENABLED (Next /\ phase' = "Stable"))
    /\ (phase = "Stable" /\ fault = "None" /\ "UEFI" \notin seen =>
          /\ ENABLED (Next /\ "UEFI" \in seen')
          /\ ENABLED (Next /\ phase' = "Decide"))
    /\ (phase = "Decide" /\ fault = "None" /\ "UEFI" \notin seen =>
          ENABLED (Next /\ cycles' = 1))

Round47 == (phase = "Stable" /\ "UEFI" \in seen) ~> (phase = "Recover" /\ checks = 1 /\ cycles = 0)
Resolves == <> (phase \in Finished)
Success ==
    /\ (fault = "None" => <> (phase = "Passed"))
    /\ (fault = "PreflightOnly" => <> (phase = "Checked"))
    /\ (fault \in RecoveryErrors => <> (phase = "Failed"))

=============================================================================
