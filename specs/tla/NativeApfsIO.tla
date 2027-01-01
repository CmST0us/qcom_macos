----------------------------- MODULE NativeApfsIO -----------------------------
EXTENDS Naturals

\* PersistentDataBoot checks publication. Exercise one request on the
\* published device. All lengths and offsets are in 4096-byte blocks.
CONSTANT UfsPages
VARIABLE capacity
First == 4430080
Limit == (capacity \div 256 - 1) * 256 - 8192
Pages == Limit - First
Chunk == 32                 \* 128 KiB per staging buffer
Retries == 50               \* additional BUSY / TASK SET FULL attempts
Kinds == {"Read", "WriteFUA", "WriteCached"}
Extent(start, length) == [start |-> start, length |-> length]
Valid == {Extent(0, 1), Extent(Pages - 1, 1), Extent(0, Chunk),
          Extent(Pages - Chunk - 1, Chunk + 1), Extent(1, 2 * Chunk + 1)}
Invalid == {Extent(0, 0), Extent(Pages, 1), Extent(Pages - 1, 2),
            Extent(Pages - Chunk, Chunk + 1), Extent(1, Pages)}
BadRequest == {"Closed", "WrongLUN", "SPI", "ShortBuffer", "WrongDirection"}
Retryable == {"Busy", "TaskSetFull"}
Fatal == {"Timeout", "Transport", "ShortCopy", "Poisoned", "Panic"}
Outcomes == {"OK", "Exhausted"} \cup Retryable \cup Fatal
SyncFaults == {"SyncBusy", "SyncExhausted", "SyncFailed"}
Terminal == {"Complete", "Error", "Declined"}

VARIABLES kind, request, fault, phase, done, stable, attempt, command, peer
fixed == <<capacity, kind, request, fault>>
transfer == <<phase, done, stable, attempt, command>>
vars == <<fixed, transfer, peer>>

Target == [memory |-> IF fault = "SPI" THEN "SPI" ELSE "UFS",
           lun |-> IF fault = "WrongLUN" THEN 1 ELSE 0,
           online |-> fault # "Closed", directionOK |-> fault # "WrongDirection",
           buffer |-> IF fault = "ShortBuffer" THEN request.length - 1 ELSE request.length]

Init ==
  /\ capacity \in {UfsPages, First + 8192 + 512, UfsPages + 269}
  /\ kind \in Kinds /\ request \in Valid \cup Invalid
  /\ fault \in IF request \in Invalid THEN {"OK"}
                ELSE BadRequest \cup Outcomes \cup (IF kind = "WriteCached" THEN SyncFaults ELSE {})
  /\ phase = "Check" /\ done = 0 /\ stable = 0 /\ attempt = 0
  /\ command = Extent(0, 0)
  /\ peer = IF kind = "WriteCached" /\ fault = "OK" THEN "Waiting" ELSE "Idle"

Admit ==
  /\ phase = "Check" /\ UNCHANGED <<command, done, stable, attempt>>
  /\ phase' = IF Target.memory = "UFS" /\ Target.lun = 0 /\ Target.online /\
                 Target.directionOK /\ Target.buffer >= request.length /\ request.start < Pages /\
                 request.length > 0 /\ request.length <= Pages - request.start
              THEN "Issue" ELSE "Declined"

Remaining == request.length - done
Issue ==
  /\ phase = "Issue" /\ phase' = "Transfer"
  /\ command' = Extent(First + request.start + done, IF Remaining > Chunk THEN Chunk ELSE Remaining)
  /\ UNCHANGED <<done, stable, attempt>>

\* Deliver failures at the last chunk so both a zero and a nonzero
\* completed prefix are possible. A successful cached write is followed
\* by an explicit SYNCHRONIZE CACHE request from the client.
Status ==
  IF phase = "Sync" THEN
    CASE fault = "SyncExhausted" -> "TaskSetFull"
      [] fault = "SyncBusy" /\ attempt = 0 -> "Busy"
      [] fault = "SyncFailed" -> "Transport"
      [] OTHER -> "OK"
  ELSE IF Remaining > Chunk THEN "OK"
  ELSE CASE fault = "Exhausted" -> "Busy"
         [] fault \in Retryable /\ attempt = 0 -> fault
         [] fault \in Fatal -> fault
         [] OTHER -> "OK"

Refused ==
  /\ phase \in {"Transfer", "Sync"} /\ Status # "OK"
  /\ UNCHANGED <<command, done, stable>>
  /\ IF Status \in Retryable /\ attempt < Retries
     THEN /\ UNCHANGED phase /\ attempt' = attempt + 1
     ELSE /\ phase' = "Error" /\ UNCHANGED attempt

\* done counts only successful whole chunks. stable records guaranteed
\* durability, not a claim that a failed physical write touched no bytes.
Transferred ==
  /\ phase = "Transfer" /\ Status = "OK"
  /\ done' = done + command.length
  /\ stable' = IF kind = "WriteFUA" THEN done' ELSE stable
  /\ attempt' = 0 /\ UNCHANGED command
  /\ phase' = CASE done' < request.length -> "Issue"
                [] kind = "WriteCached" -> "Drain"
                [] OTHER -> "Complete"

\* A second request can borrow its own buffer before a flush starts.
\* Collapse all in-flight peers into a single outstanding lease.
PeerStep ==
  /\ UNCHANGED transfer
  /\ \/ /\ peer = "Waiting" /\ phase = "Transfer" /\ peer' = "Active"
     \/ /\ peer = "Active" /\ peer' = "Idle"

Drained ==
  /\ phase = "Drain" /\ peer # "Active" /\ phase' = "Sync"
  /\ UNCHANGED <<done, stable, attempt, command>>

Synced ==
  /\ phase = "Sync" /\ Status = "OK" /\ phase' = "Complete"
  /\ stable' = done /\ attempt' = 0 /\ UNCHANGED <<command, done>>

Next ==
  /\ UNCHANGED fixed
  /\ \/ /\ UNCHANGED peer
        /\ (Admit \/ Issue \/ Refused \/ Transferred \/ Drained \/ Synced)
     \/ PeerStep
     \/ /\ phase \in Terminal /\ UNCHANGED vars

Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

TypeOK ==
  /\ kind \in Kinds /\ request \in Valid \cup Invalid
  /\ fault \in BadRequest \cup Outcomes \cup SyncFaults
  /\ phase \in Terminal \cup {"Check", "Issue", "Transfer", "Drain", "Sync"}
  /\ peer \in {"Idle", "Waiting", "Active"}
  /\ attempt \in 0..Retries /\ 0 <= stable /\ stable <= done /\ done <= request.length

DirectRange ==
  /\ Pages > 0 /\ Pages % 256 = 0 /\ First + Pages = Limit
  /\ Limit + 8192 + 256 = capacity - (capacity % 256)
  /\ (request \in Invalid \/ fault \in BadRequest =>
        phase \in {"Check", "Declined"} /\ command = Extent(0, 0) /\ done = 0)
  /\ (phase = "Transfer" =>
        /\ Target.memory = "UFS" /\ Target.lun = 0 /\ Target.online
        /\ command.start = First + request.start + done
        /\ command.start >= First /\ command.start + command.length <= Limit
        /\ command.length \in 1..Chunk /\ command.length <= Remaining)
  /\ (phase \in {"Drain", "Sync"} => kind = "WriteCached" /\ done = request.length)

FlushGate ==
  /\ (peer = "Active" => kind = "WriteCached" /\ phase \in {"Transfer", "Issue", "Drain"})
  /\ (phase = "Transfer" /\ peer = "Waiting" => ENABLED (Next /\ peer' = "Active"))
  /\ (phase = "Drain" =>
        /\ (peer # "Active" <=> ENABLED (Next /\ phase' = "Sync"))
        /\ (peer = "Waiting" => ~ENABLED (Next /\ peer' = "Active")))

Completion ==
  /\ (kind = "Read" => stable = 0)
  /\ (kind = "WriteFUA" => stable = done)
  /\ (kind = "WriteCached" /\ phase # "Complete" => stable = 0)
  /\ (phase = "Complete" => done = request.length /\ (kind = "Read" \/ stable = done))
  /\ (phase = "Error" /\ fault \in Fatal \cup {"Exhausted"} => done < request.length)
  /\ (phase = "Error" /\ fault \in {"Exhausted", "SyncExhausted"} => attempt = Retries)

RetryOrder ==
  [][ /\ (attempt' > attempt =>
            /\ phase \in {"Transfer", "Sync"} /\ Status \in Retryable
            /\ attempt' = attempt + 1 /\ UNCHANGED <<phase, command, done, stable>>)
      /\ (phase \in {"Transfer", "Sync"} /\ Status # "OK" =>
            /\ UNCHANGED <<command, done, stable>>
            /\ IF Status \in Retryable /\ attempt < Retries
               THEN phase' = phase /\ attempt' = attempt + 1 ELSE phase' = "Error")
      /\ (done' # done => phase = "Transfer" /\ Status = "OK" /\ done' = done + command.length)
      /\ (stable' > stable => Status = "OK" /\ (kind = "WriteFUA" \/ phase = "Sync"))
    ]_vars

Expected ==
  CASE request \in Invalid \/ fault \in BadRequest -> "Declined"
    [] fault \in Fatal \cup {"Exhausted", "SyncExhausted", "SyncFailed"} -> "Error"
    [] OTHER -> "Complete"

Resolves ==
  /\ (phase = "Check") ~> (phase = Expected)
  /\ (phase = "Check" /\ fault \in Retryable \cup {"SyncBusy"}) ~> (attempt = 1)
  /\ (phase = "Check" /\ fault \in {"Exhausted", "SyncExhausted"}) ~> (attempt = Retries)

=============================================================================
