-------------------------- MODULE BootSlotUpdate --------------------------
EXTENDS Naturals

\* One update, in either direction. The selected trial exercises a response
\* or a fault. Other trials return no receipt. A failed metadata commit
\* ends this selection without a handoff. A cut after commit costs a ticket.
CONSTANTS Trials, Samples
VARIABLES original, scenario, phase, disk, write, spent, launched, rounds, streak, ack

fixed == <<original, scenario>>
state == <<phase, disk, write, spent, launched, rounds, streak, ack>>
vars == <<fixed, state>>
other == 1 - original
None == 2
event == scenario[1]
focus == scenario[2]
response == IF spent = focus THEN event ELSE "NoAck"

Commits == {"Stage", "Charge", "Promote", "Rollback", "Revert"}
Terminal == {"Accepted", "Restored", "Blocked", "Cancelled"}
Manual == {"Revert", "OldDamaged", "ChangedRevert", "CancelRevert"}
Healthy == {"Login", "Desktop"} \cup Manual
Fallback == {"Forced", "Degraded", "BadCandidate"}
NoUI == {"Setup", "Chooser", "NoFrame", "NoPair", "NoSync", "MissingUSB"}
NoProof == NoUI \cup {"NoAck", "Cut", "ChangedUI", "Gap", "SameRound", "ReadOnly"}
Foreign == {"WrongBoot", "WrongSlot", "WrongDisk", "WrongPayload", "Replay", "StaleHealth", "BadCRC",
            "NoHealth", "BadData"}
Errors == {"Swap", "FlushFail", "ReadFail", "BadStable"}
UpdateRefusals == {"WrongMedia", "RecoveryPending", "ChangedState", "DegradedUpdate", "ChangedIndex", "ChangedPayload"}
Cases == ((Healthy \cup Fallback \cup NoProof \cup Foreign \cup Errors) \X (1..Trials))
         \cup ((UpdateRefusals \cup {"CancelUpdate", "PayloadFail"}) \X {0})

Seed == [stable |-> original, candidate |-> None, remaining |-> 0,
         generation |-> 1, attempt |-> 0, page |-> 0]
Empty == [receipt |-> FALSE, health |-> FALSE, data |-> 0, boot |-> 0, logBoot |-> 0,
          binding |-> FALSE, slot |-> None, payload |-> FALSE, attempt |-> 0, healthAttempt |-> 0]
Init ==
  /\ original \in {0, 1} /\ scenario \in Cases
  /\ phase = "Update" /\ disk = Seed /\ write = [op |-> "None", page |-> 0]
  /\ spent = 0 /\ launched = 0 /\ rounds = 0 /\ streak = 0 /\ ack = Empty

Move(p) == phase' = p /\ UNCHANGED <<disk, write, spent, launched, rounds, streak, ack>>

\* Reopen the exact state and update index approved by the menu. The
\* payload must also match that index before the first inactive-slot write.
UpdateKeys == IF event = "CancelUpdate" THEN <<"J3">> ELSE <<"J3", "UPDATE">>
RevertKeys == IF event = "CancelRevert" THEN <<"J3">> ELSE <<"J3", "REVERT">>
Update ==
  /\ phase = "Update"
  /\ CASE UpdateKeys # <<"J3", "UPDATE">> -> Move("Cancelled")
       [] event \in UpdateRefusals -> Move("Blocked")
       [] OTHER -> /\ phase' = "VerifyPayload" /\ write' = [op |-> "Payload", slot |-> 1 - disk.stable]
                   /\ UNCHANGED <<disk, spent, launched, rounds, streak, ack>>
VerifyPayload ==
  /\ phase = "VerifyPayload"
  /\ IF event = "PayloadFail" THEN Move("Blocked") ELSE Move("Stage")
ReviewRevert ==
  /\ phase = "ReviewRevert"
  /\ IF RevertKeys = <<"J3", "REVERT">> THEN Move("Revert") ELSE Move("Cancelled")

Confirmed ==
  /\ disk.attempt # 0 /\ ack.receipt /\ ack.health /\ ack.healthAttempt = disk.attempt /\ ack.data = 2
  /\ ack.boot = ack.logBoot /\ ack.binding /\ ack.slot = disk.candidate
  /\ ack.payload /\ ack.attempt = disk.attempt
Select ==
  /\ phase = "Select"
  /\ CASE response = "BadStable" -> Move("Blocked")
       [] response \in Fallback -> Move("Rollback")
       [] Confirmed -> Move("Promote")
       [] disk.remaining > 0 -> Move("Charge")
       [] OTHER -> Move("Rollback")

\* A write always targets the other state page. Only after flushing and
\* checking both pages can the loader expose the new choice to its caller.
Inject(f) == event = f /\ phase = "Charge" /\ spent + 1 = focus
Issue ==
  /\ phase \in Commits
  /\ IF Inject("Swap") \/ (phase = "Revert" /\ event \in {"OldDamaged", "ChangedRevert"})
     THEN Move("Blocked")
     ELSE /\ phase' = "Flush" /\ write' = [op |-> phase, page |-> 1 - disk.page]
          /\ UNCHANGED <<disk, spent, launched, rounds, streak, ack>>
Fail(f) == event = f /\ write.op = "Charge" /\ spent + 1 = focus
Flush ==
  /\ phase = "Flush"
  /\ IF Fail("FlushFail") THEN Move("Blocked") ELSE Move("Readback")

\* Charge abstracts skipping observed IDs. On a degraded rollback, retire
\* the whole range a lost charge could have used, including two skips.
Committed ==
  LET advance == IF write.op = "Rollback" /\ response = "Degraded" THEN 3 ELSE 1
      next == [disk EXCEPT !.page = write.page, !.generation = @ + advance]
  IN CASE write.op = "Stage" -> [next EXCEPT !.candidate = other, !.remaining = Trials]
       [] write.op = "Charge" -> [next EXCEPT !.attempt = next.generation, !.remaining = @ - 1]
       [] OTHER -> [next EXCEPT !.candidate = None, !.attempt = 0, !.remaining = 0,
                               !.stable = IF write.op = "Promote" THEN disk.candidate ELSE original]
After ==
  CASE write.op = "Stage" -> "Select"
    [] write.op = "Charge" -> "Handoff"
    [] write.op = "Promote" -> IF event \in Manual THEN "ReviewRevert" ELSE "Accepted"
    [] OTHER -> "Restored"
Readback ==
  /\ phase = "Readback"
  /\ IF Fail("ReadFail") THEN Move("Blocked")
     ELSE /\ disk' = Committed /\ phase' = After /\ UNCHANGED <<write, launched>>
          /\ IF write.op = "Charge"
             THEN /\ spent' = spent + 1 /\ ack' = Empty /\ rounds' = 0 /\ streak' = 0
             ELSE UNCHANGED <<spent, ack, rounds, streak>>
Handoff ==
  /\ phase = "Handoff"
  /\ IF response = "Cut" THEN Move("Select")
     ELSE /\ launched' = launched + 1
          /\ phase' = IF response = "NoAck" THEN "Select" ELSE "Sample"
          /\ UNCHANGED <<disk, write, spent, rounds, streak, ack>>

\* Sample only synced rounds after full QBH1 readiness. Login controls or
\* Finder and Dock must belong to the same UI session for all three rounds.
Sample ==
  /\ phase = "Sample"
  /\ rounds' = rounds + 1
  /\ streak' = CASE response \in NoUI -> 0
                 [] response \in {"ChangedUI", "Gap"} /\ rounds = 1 -> 1
                 [] OTHER -> streak + 1
  /\ phase' = IF rounds + 1 = Samples THEN "Publish" ELSE "Sample"
  /\ UNCHANGED <<disk, write, spent, launched, ack>>
Publish ==
  /\ phase = "Publish"
  /\ ack' = [receipt |-> streak = Samples /\ response \notin {"SameRound", "ReadOnly", "BadCRC"},
             health |-> response # "NoHealth", data |-> IF response = "BadData" THEN 3 ELSE 2,
             logBoot |-> spent, boot |-> IF response = "WrongBoot" THEN 0 ELSE spent,
             binding |-> response # "WrongDisk", payload |-> response # "WrongPayload",
             slot |-> IF response = "WrongSlot" THEN original ELSE other,
             healthAttempt |-> IF response = "StaleHealth" THEN disk.attempt - 1 ELSE disk.attempt,
             attempt |-> IF response = "Replay" THEN disk.attempt - 1 ELSE disk.attempt]
  /\ phase' = "Select"
  /\ UNCHANGED <<disk, write, spent, launched, rounds, streak>>

Next ==
  /\ UNCHANGED fixed
  /\ \/ Update \/ VerifyPayload \/ ReviewRevert \/ Select
     \/ Issue \/ Flush \/ Readback \/ Handoff \/ Sample \/ Publish
     \/ /\ phase \in Terminal /\ UNCHANGED state
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
  /\ phase \in Commits \cup Terminal \cup {"Update", "VerifyPayload", "ReviewRevert", "Select",
                                          "Flush", "Readback", "Handoff", "Sample", "Publish"}
  /\ disk.stable \in {0, 1} /\ disk.candidate \in {0, 1, None} /\ disk.page \in {0, 1}
  /\ rounds \in 0..Samples /\ streak \in 0..rounds
TrialBudget ==
  /\ launched <= spent /\ spent <= Trials
  /\ (phase = "Charge" => disk.remaining > 0)
  /\ (disk.candidate # None => disk.remaining + spent = Trials /\ disk.candidate = 1 - disk.stable)
  /\ (disk.candidate = None => disk.remaining = 0 /\ disk.attempt = 0)
  /\ (phase = "Handoff" => disk.attempt = disk.generation /\ spent > 0 /\ disk.candidate = other)
CommitIsolation ==
  /\ (write.op = "Payload" => write.slot = other /\ event # "CancelUpdate" /\ event \notin UpdateRefusals)
  /\ (phase = "Stage" => write.op = "Payload" /\ event # "PayloadFail")
  /\ (phase = "Flush" => write.page # disk.page /\ ~Fail("Swap"))
  /\ (phase = "Handoff" => write.op = "Charge" /\ write.page = disk.page)
UserspaceReady ==
  /\ (ack.receipt => streak = Samples /\ response \notin NoProof)
  /\ (phase = "Promote" => ack.attempt = disk.attempt /\ ack.healthAttempt = disk.attempt
                           /\ ack.boot = ack.logBoot /\ ack.binding /\ ack.payload)
  /\ (phase = "Promote" \/ disk.stable = other =>
       response \in Healthy /\ ack.health /\ ack.receipt /\ ack.slot = other /\ ack.data = 2)
RollbackSafety ==
  /\ (phase = "Restored" => disk.stable = original /\ disk.candidate = None)
  /\ (phase = "Accepted" => disk.stable = other /\ disk.candidate = None)
  /\ (phase = "Revert" => event # "CancelRevert" /\ disk.stable = other /\ disk.candidate = None)
  /\ (write.op = "Revert" => event = "Revert")
  /\ (event = "CancelRevert" /\ phase = "Cancelled" => disk.stable = other)
  /\ (phase = "Rollback" => response \in Fallback \/ (spent = Trials /\ ~Confirmed))
CommitOrder ==
  [][ /\ (phase' = "Readback" => phase = "Flush")
      /\ (disk' # disk => phase = "Readback" /\ disk'.page = 1 - disk.page
                        /\ disk'.generation > disk.generation /\ ~Fail("ReadFail"))
      /\ (phase' = "Restored" /\ response = "Degraded" => disk'.generation >= disk.generation + 3)
      /\ (phase' = "Handoff" => phase = "Readback" /\ spent' = spent + 1)
      /\ (launched' > launched => phase = "Handoff")
      /\ (ack'.receipt /\ ~ack.receipt => phase = "Publish")
    ]_vars
Expected ==
  CASE event \in Errors \cup UpdateRefusals \cup {"PayloadFail", "OldDamaged", "ChangedRevert"} -> "Blocked"
    [] event \in {"CancelUpdate", "CancelRevert"} -> "Cancelled"
    [] event \in {"Login", "Desktop"} -> "Accepted"
    [] OTHER -> "Restored"
Resolves ==
  /\ <>(phase = Expected)
  /\ (event \in {"Swap", "FlushFail", "ReadFail"} => <>(phase = "Charge" /\ spent + 1 = focus))
  /\ (event \in Healthy => <>(disk.stable = other /\ spent = focus))
  /\ (event \in Fallback => <>(phase = "Restored" /\ spent = focus))
  /\ (event \in NoProof \cup Foreign =>
        <>(phase = "Restored" /\ spent = Trials /\ launched = IF event = "Cut" THEN Trials - 1 ELSE Trials))
=============================================================================
