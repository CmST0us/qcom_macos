------------------------- MODULE StorageInstall -------------------------
EXTENDS Naturals, FiniteSets

\* Q8BINS02 over TCP4 or EDL. A group of equal-sized records advances as one
\* verified prefix. The static binding checks every individual native LBA.
\* Count bytes in 512-byte units so the full System fits TLC arithmetic.
CONSTANTS SystemPages, SegmentPages, EspParts, DataFirst, LogPages
VARIABLES mode, transport, target, scenario, phase, pos, tx, cmd
fixed == <<mode, transport, target, scenario>>
state == <<phase, pos, tx, cmd>>
vars == <<fixed, state>>

Disk(bus, unit, bps, count) ==
  [bus |-> bus, unit |-> unit, bps |-> bps, count |-> count, fingerprint |-> "Selected"]
\* Finite witnesses: minimum positive Data, a fractional MiB, a native
\* 512-byte tail not divisible by 4 KiB and a distinct 4Kn namespace.
Minimum == DataFirst + LogPages + 512
Targets == {Disk("UFS", 0, 4096, Minimum), Disk("UFS", 0, 4096, Minimum + 269),
            Disk("J3", 1, 512, 8 * (Minimum + 512) + 1),
            Disk("J3", 7, 4096, Minimum + 1023)}
Scale == 4096 \div target.bps
LogFirst == (target.count \div (256 * Scale) - 1) * 256 - LogPages
Span(lo, hi) == [first |-> lo, limit |-> hi]
Pages(lo, hi) == Span(lo * Scale, hi * Scale)
SystemFirst == 256 + EspParts * SegmentPages
SystemEnd == SystemFirst + SystemPages
SystemParts == (SystemPages + SegmentPages - 1) \div SegmentPages
TailFirst == SystemFirst + (SystemParts - 1) * SegmentPages
Table == 16384 \div target.bps
Data == Pages(DataFirst, LogFirst)
Ranges == [Head |-> Pages(SystemFirst, SystemFirst + SegmentPages),
           Body |-> Pages(SystemFirst + SegmentPages, TailFirst),
           Tail |-> Pages(TailFirst, SystemEnd),
           Clear |-> Pages(DataFirst - 1, DataFirst),
           EFI |-> Pages(256, SystemFirst),
           Backup |-> Span(target.count - Table - 1, target.count),
           Primary |-> Span(0, Table + 2)]
Units(r) == (r.limit - r.first) * (target.bps \div 512)
Weight(op) == CASE op = "Body" -> SystemParts - 2 [] op = "EFI" -> EspParts [] OTHER -> 1

Wire == [install |-> 1, update |-> 2, repair |-> 3, reset |-> 4]
Install == mode = "install"
Reset == mode = "reset"
\* Only these actions publish CABLE.RDY for the next boot. Only install writes the guard.
Handoff == Install \/ Reset
Tcp == transport = "TCP4"
System == {"Head", "Body", "Tail"}
Tables == {"Primary", "Backup"}
Prefix == System \cup (IF Install THEN {"Clear"} ELSE Tables)
Deferred == IF Install THEN {"EFI"} \cup Tables ELSE {"EFI"}
Order == IF Install THEN <<"Head", "Body", "Tail", "Clear", "EFI", "Backup", "Primary">>
         ELSE <<"Primary", "Backup", "Head", "Body", "Tail", "EFI">>
PublishAt == Cardinality(Prefix) + 1
Commit == SystemParts + (IF Install THEN 1 ELSE 2)
Count == Commit + EspParts + (IF Install THEN 2 ELSE 0)
step == IF pos \in DOMAIN Order THEN Order[pos] ELSE "End"
Terminal == {"Published", "Done", "Stopped", "Unacknowledged"}
fault == scenario[1]
site == scenario[2]
At(op) == site = op
BadHeader == {"OldMagic", "Mode", "Count", "Commit", "Layout", "Medium", "Size", "Capacity", "Fingerprint"}
BadRecord == {"Overrun", "Data", "WrongOp"}
BadTarget == {"Ambiguous", "OtherUnit", "SPI", "Swap", "Missing"}
Failures == {"Changed", "FlushFailed", "ReadFailed"}
\* Without an XZ source, only local Firehose can reuse an entirely
\* matching System. CHECK-only install prefixes cannot go on the wire.
ReuseOnly == ~Tcp /\ Install /\ fault \in {"Reuse", "NeedSource"}
SessionFaults ==
  IF Tcp THEN {"BadHello", "BadDigest", "Disconnect", "WrongApproval", "WrongTotal", "LostFinal",
               "ReplacedAfterR", "SlotDisk", "SlotImage"} \cup
              (IF Install THEN {"ChangedGuard", "FinalGuard"} ELSE {"ChangedNXSB", "ChangedAfterR"})
  ELSE IF Install THEN {"Reuse"} ELSE IF Reset THEN {"SlotDisk"} ELSE {}
Cases ==
  (({"OK", "Matches", "Mixed", "Zero", "ChangedInputs", "FinalGPT"} \cup SessionFaults) \X {"Session"})
  \cup (BadTarget \X {"Probe"}) \cup (BadHeader \X {"Header"})
  \cup (BadRecord \X (Prefix \cup Deferred))
  \cup (Failures \X (IF Install THEN Prefix \cup Deferred ELSE Deferred))
  \cup (IF Install /\ ~Tcp THEN {"NeedSource"} \X System ELSE {})
  \cup ((IF Handoff THEN {"BadMarker"} ELSE {"StagedEFI"}) \X {"Session"})
  \cup (IF Reset THEN {"DirtyGuard", "ChangedGuard", "FinalGuard"} \X {"Session"} ELSE {})
  \cup (IF Reset /\ Tcp THEN {<<"Menu6", "Header">>} ELSE {})
  \cup (IF Install THEN {<<"BadPayload", "Body">>, <<"Cut", "Backup">>}
        ELSE ({"Mismatch"} \X Prefix) \cup
             ({"Pending", "InvalidNXSB", "FinalNXSB"} \X {"Session"}))

\* Header and record validation precede even the first System write.
Header == [magic |-> "Q8BINS02", action |-> Wire[mode], count |-> Count, commit |-> Commit,
           sector |-> target.bps, sectors |-> target.count,
           medium |-> IF target.bus = "UFS" THEN 1 ELSE 2, version |-> 3, id |-> target.fingerprint]
Offer ==
  CASE fault = "OldMagic" -> [Header EXCEPT !.magic = "Q8BNVI01"]
    [] fault = "Mode" -> [Header EXCEPT !.action = IF Reset THEN Wire.update ELSE Wire.reset]
    [] fault = "Count" -> [Header EXCEPT !.count = @ + 1]
    [] fault = "Commit" -> [Header EXCEPT !.commit = @ - 1]
    [] fault = "Layout" -> [Header EXCEPT !.version = 2]
    [] fault = "Medium" -> [Header EXCEPT !.medium = 3 - @]
    [] fault = "Size" -> [Header EXCEPT !.sector = 2048]
    [] fault = "Capacity" -> [Header EXCEPT !.sectors = @ - 1]
    [] fault = "Fingerprint" -> [Header EXCEPT !.id = "Replacement"]
    [] OTHER -> Header
Ops(item) ==
  IF (~Install /\ item \in Prefix) \/ (ReuseOnly /\ item \in System) THEN {"CHECK"}
  ELSE IF item = "Clear" THEN {"ZERO"}
  ELSE IF item \in Tables THEN {"WRITE"} ELSE {"WRITE", "ZERO"}
Record(item) ==
  LET span == CASE At(item) /\ fault = "Overrun" -> [Ranges[item] EXCEPT !.limit = @ + 1]
                [] At(item) /\ fault = "Data" -> Data
                [] OTHER -> Ranges[item]
      op == IF At(item) /\ fault = "WrongOp"
            THEN IF "WRITE" \in Ops(item) THEN "CHECK" ELSE "WRITE"
            ELSE IF (~Install /\ item \in Prefix) \/ (ReuseOnly /\ item \in System) THEN "CHECK"
            ELSE IF item = "Clear" \/ (fault = "Zero" /\ item \notin Tables) THEN "ZERO" ELSE "WRITE"
  IN [op |-> op, span |-> span]
Valid ==
  /\ Offer = Header
  /\ (fault = "Menu6" => Offer.action \in {Wire.update, Wire.repair})
  /\ \A item \in Prefix \cup Deferred :
       Record(item).op \in Ops(item) /\ Record(item).span = Ranges[item]

Init ==
  /\ mode \in DOMAIN Wire /\ transport \in {"TCP4", "EDL"}
  /\ target \in Targets /\ scenario \in Cases
  /\ phase = "Probe" /\ pos = 1
  /\ tx = [verified |-> {}, staged |-> {}, issued |-> {}, received |-> 0,
           ack |-> 0, written |-> 0, confirmed |-> FALSE, nx |-> "None"]
  /\ cmd = [disk |-> target, item |-> "None", span |-> Span(0, 0)]
Move(p) == phase' = p /\ UNCHANGED <<pos, tx, cmd>>
Go(p, i, t) == phase' = p /\ pos' = i /\ tx' = t /\ UNCHANGED cmd
Reject == Move("Stopped")

Probe ==
  /\ phase = "Probe"
  /\ IF fault \in BadTarget \cup {"Pending", "SlotDisk"} THEN Reject
     ELSE Move(IF Tcp THEN "Hello" ELSE "LocalPlan")
Validate ==
  /\ phase \in {"Hello", "LocalPlan"}
  /\ IF fault \in {"BadHello", "BadDigest", "BadMarker", "StagedEFI"} \/ ~Valid THEN Reject
     ELSE IF Install THEN Move("Receive")
     ELSE IF fault \in {"InvalidNXSB", "DirtyGuard"} THEN Reject
     ELSE Go("Receive", 1, [tx EXCEPT !.nx = "Original"])

Matches ==
  /\ Tcp \/ step \in System
  /\ fault = "Matches" \/ (fault = "Mixed" /\ step \in {"Head", "Tail", "EFI"})
Received(t) == [t EXCEPT !.received = @ + Weight(step)]
Verified(t) == [t EXCEPT !.verified = @ \cup {step}]
Advance(t) == Go(IF tx.confirmed THEN "Publish" ELSE "Receive", pos + 1, t)
Issue ==
  /\ IF At(step) /\ fault = "Changed" THEN Reject
     ELSE /\ phase' = "Flush" /\ UNCHANGED pos
          /\ cmd' = [disk |-> target, item |-> step, span |-> Record(step).span]
          /\ tx' = [tx EXCEPT !.issued = @ \cup {step}]

\* S verifies an existing range. V on a deferred record acknowledges
\* only its buffer. A CHECK mismatch is never a request for a payload.
Receive ==
  /\ phase = "Receive"
  /\ IF step = "End" THEN Move("Ready")
     ELSE IF At(step) /\ fault \in {"Mismatch", "BadPayload", "NeedSource"} THEN Reject
     ELSE IF ~Tcp /\ step = "EFI" THEN
       IF fault \in {"ChangedInputs", "ChangedGuard"} THEN Reject
       ELSE Go("Publish", pos, [tx EXCEPT !.confirmed = TRUE])
     ELSE IF step \in Deferred THEN
       IF Matches THEN Advance(Received(tx))
       ELSE Advance(Received([tx EXCEPT !.staged = @ \cup {step}, !.ack = @ + Units(Ranges[step])]))
     ELSE IF Matches \/ Record(step).op = "CHECK" THEN Advance(Received(Verified(tx)))
     ELSE Issue
Ready ==
  /\ phase = "Ready"
  /\ IF tx.received = Count /\ tx.verified = Prefix /\ fault \notin {"ChangedNXSB", "SlotImage"}
     THEN Move("R") ELSE Reject
Confirm ==
  /\ phase = "R"
  /\ IF fault \in {"Disconnect", "ChangedInputs", "WrongApproval", "ReplacedAfterR", "ChangedGuard", "ChangedAfterR"}
     THEN Reject
     ELSE Go("Publish", PublishAt, [tx EXCEPT !.confirmed = TRUE])
Publish ==
  /\ phase = "Publish"
  /\ IF step = "End" THEN Move("Review")
     ELSE IF ~Tcp \/ step \in tx.staged THEN Issue ELSE Advance(Verified(tx))
Flush ==
  /\ phase = "Flush"
  /\ IF At(step) /\ fault = "FlushFailed" THEN Reject ELSE Move("Readback")
Readback ==
  /\ phase = "Readback"
  /\ IF At(step) /\ fault = "ReadFailed" THEN Reject
     ELSE LET t == Verified([tx EXCEPT !.written = @ + Units(cmd.span)])
          IN IF At(step) /\ fault = "Cut" THEN Go("Stopped", pos, t)
             ELSE IF Tcp /\ tx.confirmed THEN Advance(t)
             ELSE Advance(Received([t EXCEPT !.ack = @ + Units(Ranges[step])]))
Review ==
  /\ phase = "Review"
  /\ IF fault \in {"FinalGPT", "FinalNXSB", "FinalGuard"} THEN Reject
     ELSE Move(IF Tcp THEN "F" ELSE "LocalReceipt")
Finish ==
  /\ phase \in {"F", "LocalReceipt"}
  /\ LET reported == IF fault = "WrongTotal" THEN tx.written + 1 ELSE tx.written
     IN IF fault = "LostFinal" \/ reported # tx.ack THEN Move("Unacknowledged")
        ELSE Move(IF Handoff THEN "Published" ELSE "Done")

Next ==
  /\ UNCHANGED fixed
  /\ \/ Probe \/ Validate \/ Receive \/ Ready \/ Confirm \/ Publish \/ Flush \/ Readback \/ Review \/ Finish
     \/ /\ phase \in Terminal /\ UNCHANGED state
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
  /\ phase \in Terminal \cup {"Probe", "Hello", "LocalPlan", "Receive", "Ready", "R", "Publish",
                              "Flush", "Readback", "Review", "F", "LocalReceipt"}
  /\ pos \in 1..(Cardinality(DOMAIN Order) + 1) /\ tx.received \in 0..Count
  /\ tx.verified \subseteq Prefix \cup Deferred /\ tx.staged \subseteq Deferred
  /\ tx.issued \subseteq Prefix \cup Deferred /\ tx.confirmed \in BOOLEAN
  /\ tx.written <= Units(Pages(0, DataFirst)) + Units(Ranges.Primary) + Units(Ranges.Backup)
Geometry ==
  /\ Scale * target.bps = 4096 /\ Data.first < Data.limit
  /\ Order[PublishAt] = "EFI" /\ Prefix \cap Deferred = {}
  /\ SystemParts = 2099 /\ EspParts = 64 /\ Commit = (IF Install THEN 2100 ELSE 2101)
  /\ Ranges.Tail.limit - Ranges.Tail.first = (SegmentPages \div 2) * Scale
  /\ Ranges.Primary.limit <= 16 * Scale /\ Ranges.EFI.limit = Ranges.Head.first
  /\ Ranges.Head.limit = Ranges.Body.first /\ Ranges.Body.limit = Ranges.Tail.first
  /\ Ranges.Tail.limit + 1024 * Scale = Data.first /\ Ranges.Tail.limit <= Ranges.Clear.first
  /\ Ranges.Clear.first + Scale = Data.first /\ Ranges.Clear.limit = Data.first
  /\ Ranges.Backup.limit = target.count /\ Ranges.Backup.first + Table + 1 = target.count
  /\ LET margin == target.count - Data.limit - LogPages * Scale
     IN 256 * Scale <= margin /\ margin < 512 * Scale
TargetBinding ==
  /\ (fault \in BadTarget \cup BadHeader \cup BadRecord \cup {"BadHello", "BadDigest"} => tx.issued = {})
  /\ (phase = "Flush" => cmd.disk = target /\ cmd.item = step /\ ~(At(step) /\ fault = "Changed")
       /\ IF target.bus = "UFS" THEN target.unit = 0 /\ target.bps = 4096 ELSE target.bus = "J3" /\ target.unit > 0)
WriteBoundary ==
  /\ (phase = "Flush" =>
       /\ cmd.span = Ranges[step] /\ cmd.span.first < cmd.span.limit
       /\ Record(step).op \in {"WRITE", "ZERO"}
       /\ (cmd.span.limit <= Data.first \/ cmd.span.first = Ranges.Backup.first)
       /\ (step = "Clear" => Install /\ Record(step).op = "ZERO" /\ System \subseteq tx.verified)
       /\ (step \in Tables => Install /\ Record(step).op = "WRITE"))
  /\ (Tcp /\ fault = "Matches" => tx.issued = {} /\ tx.ack = 0)
  /\ (~Tcp /\ fault = "Matches" => tx.issued \cap System = {})
  /\ (ReuseOnly => tx.issued \cap System = {})
  /\ (fault = "NeedSource" => tx.issued = {})
ExistingData ==
  /\ (Install => tx.nx = "None")
  /\ (~Install =>
       /\ tx.issued \subseteq {"EFI"}
       /\ (tx.issued # {} => tx.nx = "Original" /\ System \cup Tables \subseteq tx.verified)
       /\ (fault \in {"InvalidNXSB", "Pending", "ChangedNXSB", "ChangedAfterR", "Mismatch", "StagedEFI"}
            => tx.issued = {}))
ResetAuthorization ==
  /\ (tx.confirmed => (Offer.action = 4) = Reset)
  /\ (Reset /\ tx.confirmed =>
       /\ Offer.magic = "Q8BINS02" /\ tx.nx = "Original"
       /\ fault \notin {"Menu6", "SlotDisk", "BadMarker", "DirtyGuard", "ChangedGuard"})
  /\ (Reset /\ phase = "Published" => "Clear" \notin tx.verified /\ tx.issued \subseteq {"EFI"})
Publication ==
  /\ (phase \in {"Hello", "R", "F"} => Tcp)
  /\ (phase = "Receive" /\ step = "EFI" => tx.received = Commit /\ tx.verified = Prefix)
  /\ (phase = "Receive" /\ ~Install /\ step = "Backup" => tx.verified = {"Primary"})
  /\ (phase = "Receive" /\ ~Install /\ step = "Head" => tx.verified = Tables)
  /\ ("Body" \in tx.verified => "Head" \in tx.verified)
  /\ ("Tail" \in tx.verified => "Body" \in tx.verified)
  /\ (phase = "R" => tx.received = Count /\ tx.verified = Prefix /\ ~tx.confirmed)
  /\ (tx.confirmed => Prefix \subseteq tx.verified /\ tx.received >= Commit
       /\ (Tcp => tx.received = Count)
       /\ fault \notin {"Disconnect", "ChangedInputs", "WrongApproval", "ReplacedAfterR", "ChangedGuard",
                         "SlotDisk", "SlotImage"})
  /\ (tx.issued \cap Deferred # {} => tx.confirmed)
  /\ (Install =>
       /\ ("Backup" \in tx.issued \cup tx.verified => "EFI" \in tx.verified)
       /\ ("Primary" \in tx.issued \cup tx.verified => "Backup" \in tx.verified))
  /\ (phase = "Flush" => (step \in Deferred) = tx.confirmed)
Acceptance ==
  /\ (phase \in {"F", "LocalReceipt", "Done", "Published", "Unacknowledged"} =>
       /\ tx.confirmed /\ tx.received = Count /\ tx.verified = Prefix \cup Deferred /\ tx.ack = tx.written
       /\ fault \notin {"FinalGPT", "FinalNXSB", "FinalGuard"})
  /\ (phase \in {"Done", "Published"} => fault \notin {"WrongTotal", "LostFinal"})
  /\ (phase = "Published" => Handoff /\ (Install => "Clear" \in tx.verified) /\ fault # "BadMarker")
  /\ (phase = "Done" => ~Handoff /\ tx.nx = "Original")
TransferOrder ==
  [][ /\ (phase' = "Flush" => phase \in {"Receive", "Publish"})
      /\ (phase' = "Readback" => phase = "Flush" /\ UNCHANGED cmd)
      /\ (tx'.written # tx.written => phase = "Readback" /\ tx'.written = tx.written + Units(cmd.span))
      /\ (tx'.confirmed # tx.confirmed =>
            /\ phase' = "Publish"
            /\ IF Tcp THEN phase = "R" ELSE phase = "Receive" /\ step = "EFI" /\ tx.received = Commit)
      /\ (phase' \in {"F", "LocalReceipt"} => phase = "Review")
      /\ (phase' \in {"Published", "Done"} => phase = (IF Tcp THEN "F" ELSE "LocalReceipt"))
    ]_vars
Expected ==
  CASE fault \in {"OK", "Matches", "Mixed", "Zero", "Reuse"} -> IF Handoff THEN "Published" ELSE "Done"
    [] fault \in {"WrongTotal", "LostFinal"} -> "Unacknowledged"
    [] OTHER -> "Stopped"
Resolves ==
  /\ <>(phase = Expected)
  /\ (fault \in Failures \ {"Changed"} => <>(phase = "Flush" /\ step = site))
  /\ (fault = "Cut" => <>(phase = "Stopped" /\ "Backup" \in tx.verified /\ "Primary" \notin tx.issued))
  /\ (fault = "OK" => <>(tx.issued = (IF Install THEN Prefix \cup Deferred ELSE Deferred)))
  /\ (fault = "NeedSource" => <>(phase = "Receive" /\ step = site))
  /\ (Tcp /\ fault \in {"Disconnect", "WrongApproval", "ChangedInputs", "ReplacedAfterR", "ChangedGuard", "ChangedAfterR"}
       => <>(phase = "R"))
  /\ (fault \in {"WrongTotal", "LostFinal"} => <>(phase = "F"))
=============================================================================
