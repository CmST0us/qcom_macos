------------------------------ MODULE DpuDirectScanout ------------------------------
EXTENDS Naturals

\* One validated display path, one outstanding flip.  Numbers are symbolic:
\* three final IOSurfaces use two disjoint IOVA slots.  The third reuses
\* the first address with different pages.  GOP stays identity-mapped.
GOP == 0
LastFrame == 3
Frames == 1..LastFrame
Restore == LastFrame + 1
Free == Restore + 1
Slot(n) == IF n \in Frames THEN 1 + ((n - 1) % 2) ELSE GOP
Page(n) == IF n \in Frames THEN n ELSE GOP
Flip(n) == [seq |-> n, addr |-> Slot(n)]
EmptyMap == [s \in 0..2 |-> IF s = GOP THEN GOP ELSE Free]

\* Probe results summarize live pipe/layout, firmware mapping and exclusive
\* display route evidence.  Only the display context may be taken over.
Rejected == {"ReadOnly", "UnknownPipe", "SharedUFS", "SharedUSB"}
Direct == {"Normal", "Race"}
Modes == Rejected \cup Direct
Finished == {"Bypass", "Stopped"}

\* A page identity denotes an exact ordered full-frame match. Evidence
\* summarizes reserveLocked's observations over all polls of one request.
\* Renumber fresh fences in order after the two boot jobs. Exercise both
\* directions of disagreement between hardware completion and retirement.
BootFence == 2
Writer(n) == [owner |-> "WindowServer", pages |-> n, fence |-> BootFence + n,
              done |-> BootFence + n, retired |-> TRUE]
Evidence(n) ==
    LET good == Writer(n) IN
    {good, [good EXCEPT !.done = @ + 1], [good EXCEPT !.owner = "Other"],
     [good EXCEPT !.pages = GOP], [good EXCEPT !.fence = @ - 1],
     [good EXCEPT !.done = @ - 1, !.retired = FALSE],
     [good EXCEPT !.done = @ - 1], [good EXCEPT !.retired = FALSE]}

\* The repeat shortcut is tested against all combinations of these checks.
RepeatChecks == [sameSurface : BOOLEAN, sameMemory : BOOLEAN, pipeOK : BOOLEAN, leavesOK : BOOLEAN]

VARIABLES mode, phase, closing, fault, tableHeld, firmware, binding,
          pinned, leased, produced, evidence, counts, repeated,
          front, target, command, flush, scan, tail, proofs
bank == <<tableHeld, firmware, binding>>
holds == <<pinned, leased, produced>>
resources == <<bank, holds, evidence, counts>>
swap == <<front, target, command>>
driver == <<mode, phase, closing, resources, repeated, swap>>
hardware == <<flush, scan, tail, proofs>>
vars == <<driver, hardware, fault>>
Done == phase \in Finished \/ fault # "None"

Init ==
    /\ mode \in Modes /\ phase = "Probe" /\ closing = FALSE /\ fault = "None"
    /\ tableHeld = FALSE /\ firmware = TRUE /\ binding = EmptyMap
    /\ pinned = {} /\ leased = {} /\ produced = {}
    /\ evidence = [Writer(GOP) EXCEPT !.owner = "None", !.retired = FALSE]
    /\ counts = [pins |-> 0, fence |-> BootFence, flips |-> 0] /\ repeated = {}
    /\ front = GOP /\ target = GOP /\ command = Flip(GOP)
    /\ flush = FALSE /\ scan = Flip(GOP) /\ tail = {} /\ proofs = {Flip(GOP)}

Probe ==
    /\ phase = "Probe"
    /\ phase' = IF mode \in Direct THEN "Eligible" ELSE "Bypass"
    /\ UNCHANGED <<mode, closing, resources, repeated, swap, hardware>>

\* prepare() installs only GOP.  From the first possible exposure of the
\* root, the table must survive even an inconclusive takeover readback.
PublishTable ==
    /\ phase = "Eligible" /\ phase' = "Takeover"
    /\ tableHeld' = TRUE /\ firmware' = FALSE
    /\ UNCHANGED <<mode, closing, binding, holds, evidence, counts, repeated, swap, hardware>>

VerifyTakeover ==
    /\ phase = "Takeover" /\ phase' = "Idle"
    /\ UNCHANGED <<mode, closing, resources, repeated, swap, hardware>>

\* One successful re-presentation per generation bounds the workload.
\* Normal exercises every repeat. Race can omit it or close first.
Repeat(check) ==
    /\ phase = "Idle" /\ ~closing /\ front \in Frames \ repeated
    /\ check.sameSurface /\ check.sameMemory /\ check.pipeOK /\ check.leavesOK
    /\ repeated' = repeated \cup {front}
    /\ UNCHANGED <<mode, phase, closing, resources, swap, hardware>>

Pin ==
    /\ phase = "Idle" /\ ~closing /\ front < LastFrame
    /\ mode = "Race" \/ front = GOP \/ front \in repeated
    /\ target' = front + 1 /\ pinned' = pinned \cup {target'}
    /\ counts' = [counts EXCEPT !.pins = @ + 1]
    /\ evidence' \in IF mode = "Normal" THEN {Writer(target')} ELSE Evidence(target')
    /\ phase' = "Writer"
    /\ UNCHANGED <<mode, closing, bank, leased, produced, repeated, front, command, hardware>>

\* A nonzero serial already protects these pages, including while waiting
\* for the hardware fence and the GPU import acquire on this same ticket.
Reserve ==
    /\ phase = "Writer" /\ ~closing
    /\ evidence.owner = "WindowServer" /\ evidence.pages = target
    /\ evidence.fence > counts.fence
    /\ leased' = leased \cup {target} /\ phase' = "Fence"
    /\ UNCHANGED <<mode, closing, bank, pinned, produced, evidence, counts, repeated, swap, hardware>>

ProducerDone ==
    /\ phase = "Fence" /\ ~closing
    /\ evidence.done >= evidence.fence /\ evidence.retired
    /\ produced' = produced \cup {target} /\ phase' = "Mappable"
    /\ counts' = [counts EXCEPT !.fence = evidence.fence]
    /\ UNCHANGED <<mode, closing, bank, pinned, leased, evidence, repeated, swap, hardware>>

\* map() publishes previously invalid leaves. verify() reads them back
\* before submit(). Withdrawal includes a completed TLBI.
Map ==
    /\ phase = "Mappable" /\ binding[Slot(target)] = Free
    /\ binding' = [binding EXCEPT ![Slot(target)] = target]
    /\ phase' = "Mapped"
    /\ UNCHANGED <<mode, closing, tableHeld, firmware, holds, evidence, counts, repeated, swap, hardware>>

VerifyMap ==
    /\ phase = "Mapped" /\ phase' = "Ready"
    /\ UNCHANGED <<mode, closing, resources, repeated, swap, hardware>>

\* Stop new reservations. A swap that already passed acquireProducer can
\* finish under the display lock before shutdown restores GOP.
Close ==
    /\ ~closing /\ target \in Frames
    /\ mode = "Race" \/ (phase = "Idle" /\ front = LastFrame /\ front \in repeated)
    /\ closing' = TRUE
    /\ UNCHANGED <<mode, phase, resources, repeated, swap, hardware>>

Commit ==
    /\ phase = "Ready" \/ (phase = "Idle" /\ closing)
    /\ target' = IF phase = "Idle" THEN Restore ELSE target
    /\ command' = Flip(target') /\ flush' = TRUE /\ phase' = "Posted"
    /\ counts' = IF target' = Restore THEN counts ELSE [counts EXCEPT !.flips = @ + 1]
    /\ UNCHANGED <<mode, closing, bank, holds, evidence, repeated, front, scan, tail, proofs>>

\* Hardware can make progress even after the driver has timed out.
\* Flush acceptance alone allows the old address to keep scanning.
AcceptFlush ==
    /\ flush /\ flush' = FALSE
    /\ UNCHANGED <<driver, fault, scan, tail, proofs>>

Latch ==
    /\ ~flush /\ scan # command
    /\ scan' = command /\ tail' = {scan}
    /\ UNCHANGED <<driver, fault, flush, proofs>>

\* A proof abstracts a fresh, commit-specific observation of the new
\* scan address AND exhaustion of prior DMA reads.  Establishing that
\* implication on the live pipe is a hardware obligation.  Old receipts
\* remain visible, including the initial GOP and the reused slot.
Drain ==
    /\ tail # {} /\ tail' = {} /\ proofs' = proofs \cup {scan}
    /\ UNCHANGED <<driver, fault, flush, scan>>

Confirm ==
    /\ phase = "Posted" /\ ~flush /\ command \in proofs
    /\ phase' = "Confirmed"
    /\ UNCHANGED <<mode, closing, resources, repeated, swap, hardware>>

\* During ordinary swaps, withdraw the old leaves and finish TLBI before
\* returning the old descriptor. GOP itself needs no unmap.
UnmapOld ==
    /\ phase = "Confirmed" /\ target \in Frames /\ phase' = "Returning"
    /\ binding' = IF front = GOP THEN binding ELSE [binding EXCEPT ![Slot(front)] = Free]
    /\ UNCHANGED <<mode, closing, tableHeld, firmware, holds, evidence, counts, repeated, swap, hardware>>

\* Shutdown takes a different path through restoreLocked. Keep even the
\* final slot pinned while disabling translation, synchronizing the TLB
\* and proving the saved register image and exclusive route again.
DisableCB4 ==
    /\ phase = "Confirmed" /\ target = Restore /\ phase' = "CB4Sync"
    /\ UNCHANGED <<mode, closing, resources, repeated, swap, hardware>>

SyncCB4 ==
    /\ phase = "CB4Sync" /\ phase' = "CB4Readback"
    /\ UNCHANGED <<mode, closing, resources, repeated, swap, hardware>>

RestoreCB4 ==
    /\ phase = "CB4Readback" /\ phase' = "Restored" /\ firmware' = TRUE
    /\ UNCHANGED <<mode, closing, tableHeld, binding, holds, evidence, counts, repeated, swap, hardware>>

ReleaseTable ==
    /\ phase = "Restored" /\ firmware /\ phase' = "Returning"
    /\ tableHeld' = FALSE /\ binding' = EmptyMap
    /\ UNCHANGED <<mode, closing, firmware, holds, evidence, counts, repeated, swap, hardware>>

\* releaseSlot completes the descriptor and releases its exact lease.
ReturnOld ==
    /\ phase = "Returning" /\ pinned' = pinned \ {front}
    /\ leased' = leased \ {front} /\ produced' = produced \ {front}
    /\ front' = target /\ phase' = IF target = Restore THEN "Stopped" ELSE "Idle"
    /\ UNCHANGED <<mode, closing, bank, evidence, counts, repeated, target, command, hardware>>

FailureAtPhase ==
    CASE phase = "Takeover" -> "TakeoverFailed"
      [] phase = "Writer" -> "NoProducer"
      [] phase = "Fence" -> "FenceTimeout"
      [] phase = "Mappable" -> "MapFailed"
      [] phase = "Mapped" -> "VerifyFailed"
      [] phase = "Posted" -> IF target = Restore THEN "RestoreTimeout" ELSE "LatchTimeout"
      [] phase = "Confirmed" /\ target = Restore -> "DisableFailed"
      [] phase = "Confirmed" /\ target \in Frames /\ front \in Frames -> "UnmapTimeout"
      [] phase = "CB4Sync" -> "SyncTimeout"
      [] phase = "CB4Readback" -> "RestoreFailed"
      [] phase = "Returning" /\ front \in Frames -> "ReturnFailed"
      [] OTHER -> "None"

\* Model an inconclusive recovery by retaining potentially reachable
\* resources. Successful rollback after an error is outside this trace.
Fail ==
    /\ mode = "Race"
    /\ \/ tableHeld /\ ~firmware /\ fault' = "DMA"
       \/ FailureAtPhase # "None" /\ fault' = FailureAtPhase
    /\ UNCHANGED <<driver, hardware>>

Next ==
    \/ ~Done /\ UNCHANGED fault
       /\ (Probe \/ PublishTable \/ VerifyTakeover \/ Pin \/ Reserve \/ ProducerDone
           \/ Map \/ VerifyMap \/ (\E check \in RepeatChecks : Repeat(check))
           \/ Close \/ Commit \/ Confirm \/ UnmapOld \/ DisableCB4 \/ SyncCB4
           \/ RestoreCB4 \/ ReleaseTable \/ ReturnOld)
    \/ ~Done /\ Fail
    \/ AcceptFlush \/ Latch \/ Drain
    \/ Done /\ UNCHANGED vars

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

ProbeSafety ==
    /\ (mode \in Rejected \/ phase \in {"Probe", "Eligible"} =>
          /\ ~tableHeld /\ firmware /\ binding = EmptyMap /\ pinned = {}
          /\ front = GOP /\ target = GOP /\ command = Flip(GOP)
          /\ scan = Flip(GOP) /\ tail = {} /\ ~flush)
    /\ (phase = "Takeover" => binding = EmptyMap /\ command = Flip(GOP))
    /\ binding[GOP] = GOP

\* Check all published leaves, including a mapping that has not been
\* submitted yet. A pending fence may hold a lease but no visible leaves.
ProducerSafety ==
    /\ (target \in leased =>
          /\ evidence.owner = "WindowServer" /\ evidence.pages = target
          /\ evidence.fence = BootFence + target)
    /\ (target \in produced =>
          /\ evidence.done >= evidence.fence /\ evidence.retired
          /\ counts.fence = evidence.fence)
    /\ \A s \in 1..2 : binding[s] # Free =>
          /\ tableHeld /\ Slot(binding[s]) = s /\ binding[s] \in produced

\* Check the actual fetch address independently of the driver's front.
\* Include a queued address that may still latch and any reads in flight.
ScanLifetime ==
    \A f \in {scan, command} \cup tail :
        /\ f.addr = Slot(f.seq) /\ binding[f.addr] = Page(f.seq)
        /\ (f.seq \in Frames =>
              /\ tableHeld /\ ~firmware /\ f.seq \in pinned \cap leased \cap produced)

SwapOwnership ==
    /\ pinned = {front, target} \cap Frames
    /\ leased = IF phase = "Writer" THEN pinned \ {target} ELSE pinned
    /\ produced = IF phase = "Fence" THEN leased \ {target} ELSE leased
    /\ (target \in Frames => binding[Slot(target)] =
          IF phase \in {"Writer", "Fence", "Mappable"} THEN Free ELSE target)
    /\ (front \in Frames => binding[Slot(front)] = IF phase = "Returning" THEN Free ELSE front)

Restoring == {"CB4Sync", "CB4Readback", "Restored"}
Confirmation ==
    /\ Flip(front) \in proofs
    /\ (phase \in Restoring \cup {"Confirmed", "Returning", "Stopped"} =>
          /\ scan = Flip(target) /\ command = scan /\ scan \in proofs
          /\ ~flush /\ tail = {})
    /\ (phase \in Restoring => closing /\ target = Restore /\ front \in Frames)
    /\ (tableHeld <=> phase \notin {"Probe", "Eligible", "Bypass", "Stopped"}
                      /\ ~(phase = "Returning" /\ target = Restore))
    /\ (firmware <=> ~tableHeld \/ phase = "Restored")
    /\ (phase = "Stopped" =>
          /\ closing /\ front = Restore /\ scan = Flip(Restore)
          /\ firmware /\ ~tableHeld /\ binding = EmptyMap /\ pinned = {})

\* A repeat consumes just the request. Including cumulative counts makes a
\* duplicate pin, fence advance or re-post observable even at the same IOVA.
RepeatHold ==
    [][repeated' # repeated =>
          /\ phase = "Idle" /\ ~closing /\ front \in Frames
          /\ repeated' = repeated \cup {front}
          /\ UNCHANGED <<mode, phase, closing, resources, swap, hardware, fault>>
      ]_vars

ReturnOrder ==
    [][ /\ (command' # command =>
              \/ (phase = "Ready" /\ target \in produced /\ command' = Flip(target))
              \/ (phase = "Idle" /\ closing /\ command' = Flip(Restore)))
        /\ (binding' # binding =>
              \/ (phase = "Mappable" /\ phase' = "Mapped" /\ target \in produced)
              \/ (phase = "Confirmed" /\ target \in Frames /\ phase' = "Returning")
              \/ (phase = "Restored" /\ firmware /\ phase' = "Returning"))
        /\ (pinned \ pinned' # {} =>
              /\ phase = "Returning" /\ pinned \ pinned' = {front}
              /\ binding[Slot(front)] = Free /\ scan = Flip(target) /\ tail = {}
              /\ (target = Restore => firmware /\ ~tableHeld))
        /\ (closing => closing' /\ pinned' \subseteq pinned
                        /\ leased' \subseteq leased /\ produced' \subseteq produced)
      ]_vars

CB4Order ==
    [][ /\ (phase' = "CB4Sync" /\ phase # phase' => phase = "Confirmed" /\ target = Restore)
        /\ (phase' = "CB4Readback" /\ phase # phase' => phase = "CB4Sync")
        /\ (~firmware /\ firmware' => phase = "CB4Readback" /\ phase' = "Restored")
        /\ (tableHeld /\ ~tableHeld' =>
              /\ phase = "Restored" /\ firmware /\ scan = Flip(Restore)
              /\ front \in pinned /\ UNCHANGED holds)
      ]_vars

\* Freeze software ownership on the failing step as well as every later
\* step. A late hardware latch must never unlock a frozen return.
FaultRetention ==
    [][ /\ (fault' # "None" => UNCHANGED driver)
        /\ (fault # "None" => UNCHANGED fault)
      ]_vars

\* Keep both acceptance and rejection observable. A failed check is never
\* permission to reuse the front. New frames must pass their own admission.
Admission ==
    /\ (phase = "Idle" =>
          counts = [pins |-> front, fence |-> BootFence + front, flips |-> front])
    /\ (~Done /\ phase = "Idle" /\ ~closing /\ front \in Frames \ repeated =>
          /\ ENABLED (Next /\ repeated' # repeated)
          /\ \A check \in RepeatChecks : (ENABLED Repeat(check)) <=>
                check = [sameSurface |-> TRUE, sameMemory |-> TRUE, pipeOK |-> TRUE, leavesOK |-> TRUE])
    /\ (~Done /\ phase = "Writer" =>
          (ENABLED (Next /\ phase' = "Fence")) <=>
              ~closing /\ evidence.owner = "WindowServer" /\ evidence.pages = target
                       /\ evidence.fence = BootFence + target)
    /\ (~Done /\ phase = "Fence" =>
          (ENABLED (Next /\ phase' = "Mappable")) <=>
              ~closing /\ evidence.done >= evidence.fence /\ evidence.retired)

RaceCoverage ==
    /\ (mode = "Race" /\ ~Done =>
          /\ (tableHeld /\ ~firmware => ENABLED (Next /\ fault' = "DMA"))
          /\ (FailureAtPhase # "None" => ENABLED (Next /\ fault' = FailureAtPhase))
          /\ (~closing /\ target \in Frames => ENABLED (Next /\ closing'))
          /\ (phase \notin {"Writer", "Fence"} =>
                ENABLED (Next /\ fault' = "None" /\ (front # LastFrame => closing' = closing))))
    /\ (fault # "None" /\ command \notin proofs => ENABLED (Next /\ hardware' # hardware))

\* Require a complete fault-free run, including repeats, slot reuse and
\* shutdown. Race also covers a close while the producer is still pending.
Resolves ==
    <> (CASE mode \in Rejected -> phase = "Bypass"
          [] mode = "Normal" -> phase = "Stopped" /\ repeated = Frames
                                /\ proofs = {Flip(n) : n \in 0..Restore}
          [] mode = "Race" -> phase = "Stopped" \/ fault # "None")
=============================================================================
