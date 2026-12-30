---------------------------- MODULE DpuAsyncVBlank ----------------------------
EXTENDS Naturals, Sequences

\* q8b-dpu=3. Start after probe and producer/map validation (DpuDirectScanout).
\* Each nonzero id names a distinct request, lease and set of pages. The
\* third request reuses the first IOVA. Neither ids nor IRQs need be adjacent.
GOP == 0
Requests == <<1, 2, 5>>
Ids(q) == {q[i] : i \in DOMAIN q}
Slot(id) == IF id = GOP THEN GOP ELSE 1 + ((id - 1) % 2)

\* Shrink the unsigned INTF6 frame counter to 3 bits. Each pending interval
\* spans at most three frames. Idle gaps can age an old IRQ past half range.
Start == 7
Advance(f, n) == (f + n) % 8
Forward(f, base) == (f + 8 - base) % 8 \in 1..3

\* owner is a ghost witness of the armed request that actually latched
\* on this interrupt (GOP means none). Only the other fields are observable.
Sample(n, f, last, source, busy, addr, owner) ==
    [serial |-> n, frame |-> f, last |-> last, source |-> source,
     busy |-> busy, addr |-> addr, owner |-> owner]
NoIRQ == Sample(0, Start, Start, "None", FALSE, GOP, GOP)

\* Keep only the in-flight presentation stamp. A zero serial tagged with
\* this request means a contradiction has forced use of the final IRQ.
Stamp(id, n) == [generation |-> id, serial |-> n]
Empty == Stamp(GOP, 0)

VARIABLES run, life, phase, queue, completed, canceled, reported,
          front, target, held, armed, consumed, frame, flush, scan, serial, irq, saved, stamp
family == <<queue, completed, canceled, reported>>
worker == <<armed, consumed>>
swap == <<phase, front, target, held, worker>>
driver == <<life, family, swap>>
hardware == <<frame, flush, scan>>
events == <<serial, irq, saved>>
vars == <<run, driver, hardware, events, stamp>>

HeadId == IF queue = <<>> THEN GOP ELSE Head(queue)
Pending == life = "Open" /\ phase = "Posted" /\ HeadId = target
Discarded == Stamp(target, 0)
shown == stamp.serial
Draining == {"Closing", "Timeout", "Canceled", "Error"}
Listening == life = "Open" \/ life \in Draining
Done == life \in {"Stopped", "Retained"}
AtArm == serial = armed.serial /\ frame = armed.frame
Witness == irq.owner = target /\ frame = irq.frame /\ irq.serial # consumed
Fault == serial # armed.serial /\ (irq.source # "INTF6" \/ frame = Advance(armed.frame, 7))
Steps ==
    CASE run = "Fast" -> {1}
      [] run \in {"Skipped", "Coalesced"} -> {2}
      [] frame = Advance(armed.frame, 2) -> {1}
      [] OTHER -> {1, 2}

Init ==
    /\ run \in {"Fast", "Skipped", "Coalesced", "Race"} /\ life = "Open" /\ phase = "Idle"
    /\ queue = Requests /\ completed = <<>> /\ canceled = {} /\ reported = 0
    /\ front = GOP /\ target = GOP /\ held = {}
    /\ armed = [serial |-> 0, frame |-> Start] /\ consumed = 0
    /\ frame = Start /\ flush = FALSE /\ scan = GOP
    /\ serial = 0 /\ irq = NoIRQ /\ saved = NoIRQ /\ stamp = Empty

\* Model a wider interleaving than the implementation, which holds the
\* IRQ lock through the trigger and baseline. A physical edge can still
\* occur during programming. An early IRQ cannot prove a later latch.
Submit ==
    /\ life = "Open" /\ phase = "Idle" /\ queue # <<>>
    /\ target' = HeadId /\ held' = held \cup {target'}
    /\ flush' = TRUE /\ armed' = [serial |-> serial, frame |-> frame]
    /\ phase' = "Arming"
    /\ UNCHANGED <<life, family, front, consumed, frame, scan, events>>

Arm ==
    /\ life = "Open" /\ phase = "Arming" /\ HeadId = target
    /\ armed' = [armed EXCEPT !.serial = serial] /\ phase' = "Posted"
    /\ UNCHANGED <<life, family, front, target, held, consumed, hardware, events>>

\* Acceptance alone does not change the DMA owner or publish a VBlank.
AcceptFlush ==
    /\ flush /\ flush' = FALSE
    /\ UNCHANGED <<driver, frame, scan, events>>

EarlyIRQ ==
    /\ run = "Race" /\ Listening /\ phase = "Arming" /\ ~flush /\ AtArm
    /\ frame' = Advance(frame, 1) /\ scan' = target /\ serial' = serial + 1
    /\ irq' = Sample(serial', frame', frame', "INTF6", flush, Slot(target), GOP)
    /\ UNCHANGED <<driver, flush, saved>>

Stable(edge) == Forward(edge.frame, armed.frame) /\ edge.frame = edge.last
Ready(edge) == ~edge.busy /\ edge.addr = Slot(target)

\* Ignore idle gaps and replayed snapshots before the arm baseline.
\* Never use the physical owner to select a presentation timestamp.
LastFrame == IF AtArm THEN armed.frame ELSE irq.frame
Capture(previous, lastFrame, edge) ==
    LET reliable == edge.source = "INTF6" /\ edge.serial > armed.serial
                    /\ Stable(edge) /\ edge.frame = Advance(lastFrame, 1)
    IN IF ~Pending THEN Empty
       ELSE IF ~reliable THEN Discarded
       ELSE IF previous = Empty THEN IF Ready(edge) THEN Stamp(target, edge.serial) ELSE Empty
       ELSE IF Ready(edge) THEN previous ELSE Discarded

\* Linux video-mode assumption: at a qualifying INTF6 VBlank with VIG2
\* flushed and the requested address visible, old fetches have ended.
\* Distinguish missing an IRQ from combining two IRQs in one worker wake.
VBlank(delta) ==
    /\ Listening /\ phase = "Posted" /\ ~flush /\ ~Witness /\ ~Fault
    /\ frame' = Advance(frame, delta) /\ scan' = target
    /\ serial' = serial + (IF run = "Skipped" THEN 1 ELSE delta)
    /\ irq' = Sample(serial', frame', frame', "INTF6", flush, Slot(target), target)
    \* Fold two delivered edges into one wake without adding a worker step.
    /\ stamp' = IF serial' = serial + 1 THEN Capture(stamp, LastFrame, irq')
                ELSE LET f == Advance(frame, 1)
                         first == Sample(serial + 1, f, f, "INTF6", flush, Slot(target), target)
                     IN Capture(Capture(stamp, LastFrame, first), f, irq')
    /\ saved' = IF target = 1 THEN irq' ELSE saved
    /\ UNCHANGED <<driver, flush>>

\* Inject a bad sample at arm or a contradiction after a clean edge.
\* A later flush clear cannot repair a busy IRQ, even at the right address.
FaultSources == {"Foreign", "Underrun"}
BadSamples ==
    CASE ~AtArm -> {"Busy", "OldAddress"}
      [] flush -> {"Busy"}
      [] OTHER -> FaultSources \cup {"OldAddress", "Same", "Backwards", "Torn"}
ObserveBad(kind) ==
    /\ run = "Race" /\ Listening /\ phase = "Posted"
    /\ AtArm \/ (Pending /\ Witness /\ frame = Advance(armed.frame, 1))
    /\ serial' = serial + 1
    /\ frame' = CASE kind = "Same" -> frame
                  [] kind = "Backwards" -> Advance(frame, 7)
                  [] kind = "Torn" -> Advance(frame, 2)
                  [] OTHER -> Advance(frame, 1)
    /\ LET first == IF kind = "Torn" THEN Advance(frame, 1) ELSE frame'
           source == IF kind \in FaultSources THEN kind ELSE "INTF6"
       IN irq' = Sample(serial', first, frame', source, kind = "Busy",
                        IF kind = "OldAddress" THEN Slot(front) ELSE Slot(target), GOP)
    /\ stamp' = Capture(stamp, LastFrame, irq')
    /\ UNCHANGED <<driver, flush, scan, saved>>

\* A missed interrupt may leave the hardware ahead of the worker. DMA may
\* also advance after masking or an inconclusive firmware handback.
SilentLatch ==
    /\ run = "Race" /\ phase \in {"Arming", "Posted"} /\ ~flush /\ scan # target
    /\ life \in {"Masked", "Retained"} \/ (Listening /\ phase = "Posted" /\ AtArm)
    /\ scan' = target /\ frame' = Advance(frame, 1)
    /\ UNCHANGED <<driver, flush, events>>

\* A coherent IRQ snapshot can go stale before the work loop acquires
\* displayLock. Reject it even if the DMA target is already correct.
LateWorker ==
    /\ run = "Race" /\ life = "Open" /\ phase = "Posted" /\ Witness
    /\ frame = Advance(armed.frame, 1) /\ frame' = Advance(frame, 1)
    /\ UNCHANGED <<driver, flush, scan, events>>

\* A second interrupt may replace the latest snapshot after confirmation.
\* Its time must not replace the timestamp selected for this completion.
LaterIRQ ==
    /\ run = "Race" /\ Listening /\ phase \in {"Confirmed", "Returned"}
    /\ serial = consumed /\ serial' = serial + 1 /\ frame' = Advance(frame, 1)
    /\ irq' = Sample(serial', frame', frame', "INTF6", FALSE, Slot(scan), GOP)
    /\ UNCHANGED <<driver, flush, scan, saved>>

\* Let an old A-address snapshot look forward again after an idle gap and
\* an A -> B -> A slot reuse. Delivery never increments the IRQ serial.
IdleGap ==
    /\ run = "Race" /\ life = "Open" /\ phase = "Idle" /\ front = 2
    /\ frame = irq.frame /\ frame' = Advance(frame, 4)
    /\ UNCHANGED <<driver, flush, scan, events>>

Replay ==
    /\ run = "Race" /\ Listening /\ phase = "Posted" /\ target = 5
    /\ serial = armed.serial /\ irq # saved
    /\ irq' = saved
    /\ UNCHANGED <<driver, hardware, serial, saved>>

\* The live read is independent of the IRQ. Inject one failed readback on
\* the first good boundary and allow another IRQ to supersede that sample.
Live == [last |-> frame, busy |-> flush, addr |-> Slot(target)]
Readbacks ==
    IF run = "Race" /\ Witness /\ frame = Advance(armed.frame, 1)
    THEN {Live, [Live EXCEPT !.last = Advance(frame, 1)], [Live EXCEPT !.busy = TRUE],
          [Live EXCEPT !.addr = Slot(front)]}
    ELSE {Live}

Matches(readback) ==
    /\ Stable(irq) /\ Ready(irq) /\ irq.last = frame
    /\ readback.last = frame /\ Ready(readback)

\* Consume each new snapshot at most once, including a rejected sample.
\* A work-loop retry must await another IRQ, even if CTL2 has since cleared.
CheckIRQ(readback) ==
    /\ Pending
    /\ ~Fault /\ irq.serial = serial
    /\ irq.serial # armed.serial /\ irq.serial # consumed
    /\ consumed' = irq.serial
    /\ phase' = IF Matches(readback) THEN "Confirmed" ELSE "Posted"
    \* A frame race alone permits retry with the original timestamp.
    /\ stamp' = CASE phase' = "Confirmed" /\ stamp = Discarded -> Stamp(target, consumed')
                  [] stamp # Empty /\ ~Ready(readback) -> Discarded
                  [] OTHER -> stamp
    /\ UNCHANGED <<life, family, front, target, held, armed, hardware, events>>

\* Withdrawal includes CB4 leaf removal and TLBI before releasing the pin
\* and producer lease. Completion is a separate, cancelable work-loop step.
ReturnOld ==
    /\ life = "Open" /\ phase = "Confirmed" /\ HeadId = target
    /\ held' = held \ {front} /\ front' = target /\ phase' = "Returned"
    /\ UNCHANGED <<life, family, target, worker, hardware, events>>

Finish ==
    /\ life = "Open" /\ phase = "Returned" /\ HeadId = target
    /\ phase' = "Idle" /\ queue' = Tail(queue) /\ completed' = Append(completed, target)
    /\ reported' = consumed
    /\ UNCHANGED <<life, canceled, front, target, held, worker, hardware, events>>

\* The family can revoke the head before or after the interrupt, even after
\* ReturnOld. The DPU still owns the physical submission until resolved.
Cancel ==
    /\ run = "Race" /\ life = "Open" /\ phase # "Idle" /\ HeadId = target
    /\ queue' = Tail(queue) /\ canceled' = canceled \cup {target}
    /\ UNCHANGED <<life, completed, reported, swap, hardware, events>>

\* Timeout leaves the same head available for a possible GOP retry after
\* successful recovery. Cancellation has already changed the family head.
Close ==
    /\ life = "Open"
    /\ \/ (run = "Race" \/ (phase = "Idle" /\ queue = <<>>)) /\ life' = "Closing"
       \/ run = "Race" /\ phase = "Posted" /\ HeadId = target /\ life' = "Timeout"
       \/ phase # "Idle" /\ HeadId # target /\ life' = "Canceled"
       \/ phase = "Posted" /\ Fault /\ life' = "Error"
    /\ UNCHANGED <<family, swap, hardware, events>>

Mask ==
    /\ life \in Draining /\ life' = "Masked"
    /\ UNCHANGED <<family, swap, hardware, events>>

\* Mask and synchronize IRQ callbacks before switching to GOP. Collapse
\* confirmed GOP drain and CB4 restoration into one successful observation.
Restore ==
    /\ life = "Masked" /\ ~flush /\ life' = "Restored" /\ scan' = GOP
    /\ UNCHANGED <<family, swap, frame, flush, events>>

Release ==
    /\ life = "Restored" /\ life' = "Stopped"
    /\ front' = GOP /\ target' = GOP /\ held' = {} /\ phase' = "Idle"
    /\ UNCHANGED <<family, worker, hardware, events>>

Retain ==
    /\ run = "Race" /\ life = "Masked" /\ held # {} /\ life' = "Retained"
    /\ UNCHANGED <<family, swap, hardware, events>>

Next ==
    /\ UNCHANGED run
    /\ \/ (Submit \/ Arm \/ AcceptFlush \/ EarlyIRQ \/ SilentLatch \/ LateWorker \/ LaterIRQ
           \/ IdleGap \/ Replay \/ ReturnOld \/ Mask \/ Restore \/ Release \/ Retain)
          /\ UNCHANGED stamp
       \/ \E d \in Steps : VBlank(d)
       \/ \E kind \in BadSamples : ObserveBad(kind)
       \/ \E value \in Readbacks : CheckIRQ(value)
       \/ (Finish \/ Cancel \/ Close) /\ stamp' = Empty
       \/ Done /\ UNCHANGED vars

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

ScanLifetime ==
    /\ held = ({front, target} \ {GOP}) /\ scan \in held \cup {GOP}
    /\ (front # target => Slot(front) # Slot(target))
    /\ (phase \in {"Idle", "Returned"} <=> front = target)
    /\ (flush => phase \in {"Arming", "Posted"} /\ target \in held)
    /\ (life \in {"Restored", "Stopped"} => scan = GOP /\ ~flush)
    /\ (life = "Stopped" => held = {} /\ phase = "Idle")
    /\ (life = "Retained" => held # {})

\* Check the physical witness independently of the software predicate.
Confirmation ==
    /\ reported <= consumed /\ consumed <= serial /\ armed.serial <= serial
    /\ (stamp # Empty =>
          /\ life = "Open" /\ HeadId = target /\ stamp.generation = target
          /\ phase \in {"Posted", "Confirmed", "Returned"}
          /\ stamp = Discarded \/ (armed.serial < shown /\ shown <= serial))
    /\ (phase \in {"Confirmed", "Returned"} =>
          /\ consumed > armed.serial /\ ~flush
          /\ (life = "Open" /\ HeadId = target =>
                reported <= armed.serial /\ armed.serial < shown /\ shown <= consumed)
          /\ (irq.serial = consumed => irq.owner = target)
          /\ (life # "Restored" => scan = target))
    /\ (phase = "Idle" /\ life = "Open" => scan = front)

Ordered(q) == \A i, j \in DOMAIN q : i < j => q[i] < q[j]
QueueOwnership ==
    /\ Ordered(queue) /\ Ordered(completed)
    /\ Ids(queue) \cup Ids(completed) \cup canceled = Ids(Requests)
    /\ Ids(queue) \cap Ids(completed) = {}
    /\ (Ids(queue) \cup Ids(completed)) \cap canceled = {}
    /\ (life = "Timeout" => HeadId = target /\ phase = "Posted")
    /\ (life = "Canceled" => HeadId # target /\ target \in canceled)
    /\ (phase # "Idle" => target = HeadId \/ target \in canceled)

\* Independent oracle: the first delivered IRQ in a good batch owns
\* serial + 1. A gap after it or a bad physical witness rules it out.
PresentationOrder ==
    /\ (Pending /\ serial' > serial =>
          IF irq'.owner # target THEN shown' = 0 /\ (stamp # Empty => stamp' = Discarded)
          ELSE IF run = "Skipped" \/ (~AtArm /\ frame # irq.frame) THEN stamp' = Discarded
          ELSE stamp' = IF stamp = Empty THEN Stamp(target, serial + 1) ELSE stamp)
    /\ (Pending /\ phase' = "Confirmed" =>
          shown' = IF stamp = Discarded THEN irq.serial ELSE shown)
    /\ (phase \in {"Confirmed", "Returned"} /\ life' = "Open" /\ HeadId' = target =>
          UNCHANGED stamp)
    \* The last reported release bounds every previous presentation.
    /\ (completed' # completed =>
          /\ stamp.generation = target /\ reported < shown /\ shown <= reported'
          /\ (run = "Coalesced" => shown = armed.serial + 1 /\ consumed = shown + 1)
          /\ (run \in {"Fast", "Skipped"} => shown = consumed))

RetirementOrder ==
    [][ /\ PresentationOrder
        /\ (phase' = "Arming" /\ phase # "Arming" =>
              /\ life = "Open" /\ phase = "Idle" /\ target' = HeadId
              /\ armed' = [serial |-> serial, frame |-> frame] /\ flush')
        /\ (phase' = "Posted" /\ phase # "Posted" =>
              /\ life = "Open" /\ phase = "Arming" /\ armed'.serial = serial
              /\ armed'.frame = armed.frame /\ UNCHANGED <<target, held>>)
        /\ (consumed' # consumed =>
              /\ life = "Open" /\ phase = "Posted" /\ HeadId = target
              /\ consumed' = serial /\ serial > armed.serial /\ serial > consumed
              /\ UNCHANGED <<family, front, target, held, armed, hardware, events>>)
        /\ (phase' = "Confirmed" /\ phase # "Confirmed" => consumed' = irq.serial /\ Witness)
        /\ (phase # "Idle" /\ life # "Restored" => UNCHANGED target)
        /\ (events' # events => UNCHANGED driver)
        /\ (held \ held' # {} =>
              \/ (life = "Open" /\ phase = "Confirmed" /\ scan = target
                  /\ HeadId = target /\ held \ held' = {front})
              \/ (life = "Restored" /\ scan = GOP /\ life' = "Stopped"))
        /\ (completed' # completed \/ reported' # reported =>
              /\ life = "Open" /\ phase = "Returned" /\ target = HeadId
              /\ scan = target /\ held = {target} /\ reported' = consumed /\ reported' > reported
              /\ completed' = Append(completed, target) /\ queue' = Tail(queue))
        /\ (life' # "Open" => UNCHANGED family /\ held' \subseteq held)
        /\ (life # "Open" => life' # "Open")
        /\ (~Listening => UNCHANGED events)
        /\ (life' = "Restored" /\ life # life' => life = "Masked" /\ ~flush /\ UNCHANGED swap)
        /\ (life' = "Stopped" /\ life # life' => life = "Restored" /\ scan = GOP)
        /\ (life' = "Retained" => UNCHANGED <<family, swap>>)
        /\ (Done => UNCHANGED driver)
      ]_vars

\* Executable model tests. Require the valid next step and the competing
\* adverse steps to be enabled, so removing either path fails the check.
WorkerCoverage ==
    /\ (life = "Open" /\ phase = "Idle" /\ queue # <<>> => ENABLED (Next /\ phase' = "Arming"))
    /\ (life = "Open" /\ phase = "Arming" /\ HeadId = target => ENABLED (Next /\ phase' = "Posted"))
    /\ (life = "Open" /\ phase = "Posted" =>
          /\ ((ENABLED (Next /\ phase' = "Confirmed")) <=> Witness /\ HeadId = target)
          /\ ((ENABLED CheckIRQ(Live)) <=>
                HeadId = target /\ ~Fault /\ irq.serial > armed.serial /\ irq.serial > consumed)
          /\ ((ENABLED (Next /\ consumed' # consumed)) <=> ENABLED CheckIRQ(Live))
          /\ (run = "Race" /\ HeadId = target /\ Witness /\ frame = Advance(armed.frame, 1) =>
                /\ ENABLED (Next /\ consumed' # consumed /\ phase' = "Posted" /\ stamp' = stamp)
                /\ ENABLED (Next /\ consumed' # consumed /\ phase' = "Posted" /\ stamp' = Discarded)
                /\ \A value \in Readbacks \ {Live} :
                      ENABLED (CheckIRQ(value) /\ phase' = "Posted"
                               /\ stamp' = IF value.last # frame THEN stamp ELSE Discarded))
          /\ (~flush /\ ~Witness /\ ~Fault =>
                \A d \in Steps : ENABLED (Next /\ irq'.owner = target /\ frame' = Advance(frame, d))))
    /\ (life = "Open" /\ phase = "Confirmed" =>
          ((ENABLED (Next /\ phase' = "Returned")) <=> HeadId = target))
    /\ (life = "Open" /\ phase = "Returned" =>
          ((ENABLED (Next /\ completed' # completed)) <=> HeadId = target))

RaceCoverage ==
    run = "Race" =>
        /\ (life = "Open" =>
              /\ ENABLED (Next /\ life' = "Closing")
              /\ (phase = "Idle" /\ front = 2 /\ frame = irq.frame =>
                    ENABLED (Next /\ frame' = Advance(frame, 4)))
              /\ (phase # "Idle" /\ HeadId = target => ENABLED (Next /\ life' = life /\ target \in canceled'))
              /\ (phase # "Idle" /\ HeadId # target => ENABLED (Next /\ life' = "Canceled"))
              /\ (phase = "Arming" /\ ~flush /\ AtArm => ENABLED (Next /\ serial' > serial))
              /\ (phase \in {"Confirmed", "Returned"} /\ serial = consumed => ENABLED (Next /\ serial' > serial))
              /\ (phase = "Posted" =>
                    /\ (HeadId = target => ENABLED (Next /\ life' = "Timeout"))
                    /\ (Fault => ENABLED (Next /\ life' = "Error"))
                    /\ (Witness /\ frame = Advance(armed.frame, 1) =>
                          /\ ENABLED (Next /\ frame' # frame /\ serial' = serial)
                          /\ (HeadId = target =>
                                \A kind \in {"Busy", "OldAddress"} : ENABLED (Next /\ ObserveBad(kind))))
                    /\ (AtArm =>
                          /\ \A kind \in BadSamples : ENABLED (Next /\ ObserveBad(kind))
                          /\ (~flush /\ HeadId = target =>
                                ENABLED (Next /\ serial' = serial + 2 /\ shown' = serial + 1))
                          /\ (~flush => ENABLED (Next /\ scan' = target /\ serial' = serial))
                          /\ (target = 5 /\ irq # saved => ENABLED (Next /\ irq' = saved)))))
        /\ (life \in Draining /\ phase = "Posted" /\ ~flush /\ ~Witness /\ ~Fault =>
              ENABLED (Next /\ irq'.owner = target))

RecoveryCoverage ==
    /\ (life \in Draining => ENABLED (Next /\ life' = "Masked"))
    /\ (life = "Masked" =>
          /\ ((ENABLED (Next /\ life' = "Restored")) <=> ~flush)
          /\ (run = "Race" /\ held # {} => ENABLED (Next /\ life' = "Retained")))
    /\ (life = "Retained" /\ phase \in {"Arming", "Posted"} /\ scan # target =>
          ENABLED (Next /\ hardware' # hardware))

\* Require three real retirements in all fault-free runs, including wrap
\* and slot reuse. A stalled IRQ in Race can resolve by watchdog or shutdown.
Resolves ==
    <> (IF run = "Race" THEN Done
        ELSE life = "Stopped" /\ completed = Requests
             /\ serial = (IF run = "Coalesced" THEN 6 ELSE 3)
             /\ frame = Advance(Start, IF run = "Fast" THEN 3 ELSE 6))
=============================================================================
