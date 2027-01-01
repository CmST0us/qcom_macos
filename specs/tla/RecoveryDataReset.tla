------------------------ MODULE RecoveryDataReset ------------------------
EXTENDS Naturals

\* Single-slot UFS LUN 0 or J3. A checked write represents a class of native
\* sector transfers. Firmware invalidates only the 4 KiB filesystem signature.
\* One interruption can reopen PREPARED, then READY needs a separate visit.
CONSTANTS SystemEnd, TxnBlock, DataFirst, LogPages, UfsPages, J3Sectors512
VARIABLES target, initial, request, scenario,
          phase, job, volume, visit, consent, issued, cmd

Disk(bus, id, bps, count) == [bus |-> bus, unit |-> id, sector |-> bps, count |-> count]
Targets == {Disk("UFS", 0, 4096, UfsPages), Disk("UFS", 0, 4096, UfsPages + 269),
            Disk("J3", 1, 512, J3Sectors512), Disk("J3", 7, 4096, J3Sectors512 \div 8)}
Ufs == target.bus = "UFS"
sector == target.sector
fixed == <<target, initial, request, scenario>>
fault == scenario[1]
site == scenario[2]
state == <<phase, job, volume, visit, consent, issued, cmd>>
vars == <<fixed, state>>
Terminal == {"Done", "Checked", "Blocked", "Cancelled", "LogAllowed", "Cable"}
Jobs == {"Empty", "PREPARED", "READY", "Torn", "NoMagic"}
DataOps == {"Header", "Format"}
RecordOps == {"Prepare", "Seal", "Close"}
Writes == DataOps \cup RecordOps
BeforeReady == Writes \ {"Seal", "Close"}
Interrupts == {"Cut", "RetryCancel", "RetrySwap"}
BadJob == {"Controller", "Namespace", "MissingBundle", "OtherSystem", "OldPrimary",
           "OldBackup", "BadAttempt", "BadChecksum"}

\* Inputs include invalid requests even if the menu would hide the action.
Allowed == {<<"Empty", "Reset">>, <<"PREPARED", "Reset">>, <<"READY", "Finish">>,
            <<"Empty", "Check">>, <<"READY", "Check">>}
RecoveryCases ==
  {<<"OK", "None">>} \cup ({"ReadyMarker", "MarkerError", "CloseError"} \X {"Open"})
  \cup IF <<initial, request>> \notin Allowed THEN {} ELSE
      ({"OtherESP", "SlotFiles", "ESPReadFail", "UnknownController", "BadGPT"} \X {"Probe"})
      \cup ({"System", "RecordChanged"} \X {"Inspect"})
      \cup (IF initial = "Empty" THEN {<<"Uninstalled", "Probe">>} ELSE BadJob \X {"Probe"})
      \cup (IF initial = "READY" THEN {"BadNXSB", "OtherBundle"} \X {"Probe"} ELSE {})
      \cup (IF initial = "PREPARED" THEN {<<"NewBundle", "Probe">>} ELSE {})
      \cup IF request = "Check" THEN {} ELSE
          ({"NoTarget", "WrongMedium", "Cancel"} \X {"Menu"})
          \cup ({"FinalGPT", "FinalNXSB"} \X {"VerifyClose"})
          \cup IF request = "Finish" THEN
              {"Swap", "FlushFail", "ReadFail", "ChangedNXSB"} \X {"Close"}
          ELSE
              (Interrupts \X BeforeReady)
              \cup ({"Swap", "FlushFail", "ReadFail"} \X Writes)
              \cup ({"Underflow", "Overrun", "EmptyWrite"} \X DataOps)
              \cup ({"ShiftRecord"} \X RecordOps)
              \cup {<<"NoReset", "Menu">>, <<"FinishCancel", "Menu">>,
                    <<"Unsealed", "Seal">>, <<"ChangedNXSB", "Close">>}
Cases == IF request = "Boot"
         THEN {<<"OK", "None">>, <<"BadGPT", "BootGPT">>, <<"GuardReadFail", "ReadGuard">>}
         ELSE RecoveryCases

Scale == 4096 \div sector
SectorCount == target.count
LogFirst == (SectorCount \div (256 * Scale) - 1) * 256 - LogPages
Span(lo, hi) == [first |-> lo, limit |-> hi]
Blocks(lo, hi) == Span(lo * Scale, hi * Scale)
Data == Blocks(DataFirst, LogFirst)
Record == Blocks(TxnBlock, TxnBlock + 1)
Plan(op) ==
  IF op = "Header" THEN Blocks(DataFirst, DataFirst + 1)
  ELSE IF op = "Format" THEN Data ELSE Record
At(op) == site = op /\ visit # "Retry"
Range ==
  CASE ~At(phase) -> Plan(phase)
    [] fault = "Underflow" -> Span(Data.first - 1, Data.first)
    [] fault = "Overrun" -> Span(Data.limit - Scale, Data.limit + 1)
    [] fault = "EmptyWrite" -> Span(Data.first, Data.first)
    [] fault = "ShiftRecord" -> Blocks(TxnBlock - 1, TxnBlock)
    [] OTHER -> Plan(phase)
\* On 4Kn a one-sector underflow aliases the legal transaction page.
\* Bind each caller to its own window as well as the device-wide fence.
InBounds(r) ==
  IF phase \in RecordOps THEN r = Record
  ELSE Data.first <= r.first /\ r.first < r.limit /\ r.limit <= Data.limit

Init ==
  /\ target \in Targets
  /\ initial \in Jobs
  /\ request \in {"Check", "Finish", "Reset", "Boot"}
  /\ scenario \in Cases
  /\ phase = IF request = "Boot" THEN "BootGPT" ELSE "Open"
  /\ job = initial /\ visit = "First"
  /\ volume = CASE initial = "PREPARED" -> "Partial"
                [] initial = "READY" -> "APFS"
                [] OTHER -> "Old"
  /\ consent = <<>> /\ issued = {}
  /\ cmd = [op |-> "None", span |-> Span(0, 0), sameDisk |-> FALSE]

Move(p) == phase' = p /\ UNCHANGED <<job, volume, visit, consent, issued, cmd>>
\* Only EFI_NOT_FOUND opens the manual menu. A present CABLE.RDY is
\* handed to CableInstall, which validates the index and consumes READY.
Open ==
  /\ phase = "Open"
  /\ CASE fault = "ReadyMarker" -> Move("Cable")
       [] fault \in {"MarkerError", "CloseError"} -> Move("Blocked")
       [] OTHER -> Move("Probe")
Mode == IF visit = "Finish" THEN "Finish" ELSE request
Matching ==
  /\ fault \notin {"OtherESP", "UnknownController", "BadGPT"}
  /\ fault \notin {"SlotFiles", "ESPReadFail"}
  /\ ~(visit = "Retry" /\ fault = "RetrySwap")
  /\ CASE job = "Empty" -> fault # "Uninstalled" /\ volume = "Old"
       [] job = "PREPARED" -> fault \notin BadJob
       [] job = "READY" -> fault \notin BadJob /\ volume = "APFS" /\ fault \notin {"BadNXSB", "OtherBundle"}
       [] OTHER -> FALSE
Probe ==
  /\ phase = "Probe"
  /\ IF Matching /\ CASE Mode = "Check" -> job # "PREPARED"
                      [] Mode = "Finish" -> job = "READY"
                      [] OTHER -> job # "READY"
     THEN Move("Review") ELSE Move("Blocked")

TargetKey == IF Ufs THEN "UFS0" ELSE "J3"
ResetKeys == <<TargetKey, "RESET", "Y">>
FinishKeys == <<TargetKey, "FINISH">>
Required == CASE Mode = "Reset" -> ResetKeys [] Mode = "Finish" -> FinishKeys [] OTHER -> <<>>
Reply ==
  CASE fault = "NoTarget" -> <<"Other">>
    [] fault = "WrongMedium" -> [Required EXCEPT ![1] = IF Ufs THEN "J3" ELSE "UFS0"]
    [] fault = "NoReset" -> <<TargetKey, "Y">>
    [] fault = "Cancel" \/ (visit = "Retry" /\ fault = "RetryCancel")
       \/ (visit = "Finish" /\ fault = "FinishCancel") -> <<TargetKey>>
    [] OTHER -> Required
Review ==
  /\ phase = "Review"
  /\ IF Reply = Required
     THEN /\ phase' = "Inspect" /\ consent' = Reply
          /\ UNCHANGED <<job, volume, visit, issued, cmd>>
     ELSE Move("Cancelled")
\* System models the SHNGROOT header chunk on Reset and Finish.
\* Explicit Check compares the entire installed System.
Inspect ==
  /\ phase = "Inspect"
  /\ IF fault \in {"System", "RecordChanged"} THEN Move("Blocked")
     ELSE IF Mode = "Check" THEN Move("Checked")
     ELSE IF Mode = "Finish" THEN Move("Close") ELSE Move("Prepare")

\* Data is writable only after readback of PREPARED. Format summarizes
\* newfs writes within Data, template restoration and closing the window.
SameDisk == ~(At(phase) /\ fault = "Swap")
Issue ==
  /\ phase \in Writes
  /\ IF SameDisk /\ InBounds(Range)
        /\ ~(phase = "Seal" /\ fault = "Unsealed")
        /\ ~(phase = "Close" /\ fault = "ChangedNXSB")
     THEN /\ phase' = "Flush" /\ issued' = issued \cup {phase}
          /\ cmd' = [op |-> phase, span |-> Range, sameDisk |-> SameDisk]
          /\ UNCHANGED <<job, volume, visit, consent>>
     ELSE Move("Blocked")
Flush ==
  /\ phase = "Flush"
  /\ IF At(cmd.op) /\ fault = "FlushFail" THEN Move("Blocked") ELSE Move("Readback")

\* job and volume record the last verified state. An I/O error stops this
\* invocation with unknown persistence. A cut here follows a verified step.
After == [Prepare |-> "Header", Header |-> "Format",
          Format |-> "Seal", Seal |-> "BootGPT", Close |-> "VerifyClose"]
Readback ==
  /\ phase = "Readback"
  /\ IF At(cmd.op) /\ fault = "ReadFail" THEN Move("Blocked")
     ELSE /\ job' = CASE cmd.op = "Prepare" -> "PREPARED"
                      [] cmd.op = "Seal" -> "READY"
                      [] cmd.op = "Close" -> "Empty"
                      [] OTHER -> job
          /\ volume' = CASE cmd.op = "Header" -> "Partial"
                         [] cmd.op = "Format" -> "APFS"
                         [] OTHER -> volume
          /\ phase' = IF At(cmd.op) /\ fault \in Interrupts THEN "BootGPT" ELSE After[cmd.op]
          /\ UNCHANGED <<visit, consent, issued, cmd>>
VerifyClose ==
  /\ phase = "VerifyClose"
  /\ IF fault \in {"FinalGPT", "FinalNXSB"} THEN Move("Blocked") ELSE Move("BootGPT")

\* Probe ordinary boot on its own, at a cut, after READY and after FINISH.
\* Torn retains the magic, NoMagic has unknown bytes without that prefix.
\* Reaching the log only means this guard allowed the next read.
Boot ==
  \/ /\ phase = "BootGPT"
     /\ IF fault = "BadGPT" THEN Move("Blocked") ELSE Move("ReadGuard")
  \/ /\ phase = "ReadGuard"
     /\ CASE fault = "GuardReadFail" -> Move("Blocked")
          [] fault # "GuardReadFail" /\ job \in {"PREPARED", "READY", "Torn"} -> Move("NotReady")
          [] OTHER -> Move("ReadLog")
  \/ /\ phase = "NotReady"
     /\ IF request = "Boot" THEN Move("Blocked") ELSE Move("Reopen")
  \/ /\ phase = "ReadLog"
     /\ IF request = "Boot" THEN Move("LogAllowed") ELSE Move("Done")
Reopen ==
  /\ phase = "Reopen"
  /\ visit' = IF job = "READY" THEN "Finish" ELSE "Retry"
  /\ phase' = "Open" /\ consent' = <<>>
  /\ UNCHANGED <<job, volume, issued, cmd>>

Next ==
  /\ UNCHANGED fixed
  /\ \/ Open \/ Probe \/ Review \/ Inspect \/ Issue \/ Flush \/ Readback \/ VerifyClose \/ Boot \/ Reopen
     \/ /\ phase \in Terminal /\ UNCHANGED state
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
  /\ phase \in Terminal \cup Writes \cup {"Open", "Probe", "Review", "Inspect", "Flush", "Readback", "Reopen",
                                          "VerifyClose", "BootGPT", "ReadGuard", "NotReady", "ReadLog"}
  /\ job \in Jobs /\ volume \in {"Old", "Partial", "APFS"}
  /\ visit \in {"First", "Retry", "Finish"} /\ issued \subseteq Writes
WriteBoundary ==
  /\ SystemEnd <= TxnBlock /\ TxnBlock + 1 = DataFirst /\ DataFirst < LogFirst
  /\ Data.limit + (LogPages + 256) * Scale = SectorCount - (SectorCount % (256 * Scale))
  /\ (phase = "Flush" /\ cmd.op = "Header" => cmd.span = Blocks(DataFirst, DataFirst + 1))
  /\ (phase = "Flush" =>
       IF cmd.op \in RecordOps THEN cmd.span = Span(Data.first - Scale, Data.first)
       ELSE Data.first <= cmd.span.first /\ cmd.span.first < cmd.span.limit /\ cmd.span.limit <= Data.limit)
ExplicitConsent ==
  /\ (phase \in {"Open", "Probe", "Review"} => consent = <<>>)
  /\ (request = "Check" \/ fault = "WrongMedium" => issued = {})
  /\ (phase = "Flush" => consent = Reply /\ consent = IF cmd.op = "Close" THEN FinishKeys ELSE ResetKeys)
MediaBinding ==
  /\ (IF Ufs THEN target.unit = 0 /\ sector = 4096 ELSE target.bus = "J3" /\ target.unit > 0)
  /\ (fault \in {"SlotFiles", "ESPReadFail"} => phase \in {"Open", "Probe", "Blocked"})
  /\ (phase = "Flush" => cmd.sameDisk /\ fault \notin BadJob \cup
        {"OtherESP", "UnknownController", "BadGPT", "BadNXSB", "OtherBundle", "Uninstalled", "System", "RecordChanged"}
        /\ ~(visit = "Retry" /\ fault = "RetrySwap"))
  /\ (phase = "Flush" /\ cmd.op = "Close" => fault # "ChangedNXSB")
MarkerRouting ==
  /\ (fault \in {"ReadyMarker", "MarkerError", "CloseError"} =>
       phase \in {"Open", "Cable", "Blocked"} /\ issued = {} /\ consent = <<>>)
  /\ (phase = "Cable" => fault = "ReadyMarker")
PreparedFirst ==
  /\ (phase = "Flush" /\ cmd.op \in DataOps \cup {"Seal"} => job = "PREPARED" /\ "Prepare" \in issued)
  /\ (phase = "Flush" /\ cmd.op = "Format" => volume = "Partial" /\ "Header" \in issued)
  /\ (phase = "Flush" /\ cmd.op = "Seal" => volume = "APFS" /\ fault # "Unsealed")
ReadyOnly ==
  /\ (initial = "READY" => issued \subseteq {"Close"})
  /\ (phase = "Flush" => (cmd.op = "Close") = (job = "READY"))
  /\ (phase = "Done" => job = "Empty" /\ volume = "APFS" /\ "Close" \in issued)
BootGuard ==
  /\ (request = "Boot" => issued = {})
  /\ (phase = "ReadGuard" => fault # "BadGPT")
  /\ (phase = "NotReady" => job \notin {"Empty", "NoMagic"} /\ fault # "GuardReadFail")
  /\ (phase = "ReadLog" => job \in {"Empty", "NoMagic"} /\ fault # "GuardReadFail"
                         /\ (request = "Boot" \/ ("Close" \in issued /\ consent = FinishKeys)))
WriteOrder ==
  [][ /\ (phase' = "Readback" => phase = "Flush")
      /\ (job' # job \/ volume' # volume => phase = "Readback")
      /\ (phase = "Reopen" => phase' = "Open" /\ consent' = <<>>)
      /\ (phase' = "Probe" => phase = "Open")
      /\ (phase' = "Header" => phase = "Readback" /\ cmd.op = "Prepare")
      /\ (phase' = "Format" => phase = "Readback" /\ cmd.op = "Header")
      /\ (phase' = "VerifyClose" => phase = "Readback" /\ cmd.op = "Close")
      /\ (phase' = "ReadGuard" => phase = "BootGPT")
      /\ (phase' = "ReadLog" => phase = "ReadGuard")
      /\ (phase' = "Done" => phase = "ReadLog")
    ]_vars
Expected ==
  IF request = "Boot" THEN
    IF fault = "OK" /\ initial \in {"Empty", "NoMagic"} THEN "LogAllowed" ELSE "Blocked"
  ELSE IF fault = "ReadyMarker" THEN "Cable"
  ELSE IF <<initial, request>> \notin Allowed THEN "Blocked"
  ELSE IF fault \in {"NoTarget", "WrongMedium", "NoReset", "Cancel", "RetryCancel", "FinishCancel"} THEN "Cancelled"
  ELSE IF fault \notin {"OK", "Cut", "NewBundle"} THEN "Blocked"
  ELSE IF request = "Check" THEN "Checked" ELSE "Done"
Resolves ==
  /\ <>(phase = Expected)
  /\ (site \in Writes \cup {"Inspect", "VerifyClose", "ReadGuard"} => <>(phase = site))
  /\ (request = "Boot" /\ fault = "OK" /\ initial \in {"PREPARED", "READY", "Torn"} => <>(phase = "NotReady"))
  /\ (fault \in Interrupts => <>(phase = "NotReady" /\ job = "PREPARED"))
  /\ (fault \in Interrupts => <>(visit = "Retry" /\ job = "PREPARED"))
  /\ (fault = "Cut" => <>(visit = "Retry" /\ phase = "Flush" /\ cmd.op = "Prepare"))
  /\ (request = "Reset" /\ Expected = "Done" => <>(visit = "Finish" /\ job = "READY"))
  /\ (request = "Reset" /\ Expected = "Done" => <>(phase = "NotReady" /\ job = "READY"))
=============================================================================
