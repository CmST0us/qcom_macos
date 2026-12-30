---------------------------- MODULE RenderChannelLifecycle ----------------------------
EXTENDS Naturals, Sequences, FiniteSets

\* Two frontends and two workers, each worker admits a single client. The
\* driver lock serialises opens and closes. Model a pair lost during a frame
\* and a client that dies before the worker opens. All rings start empty.
Clients == 1..2
Workers == 3..4
Peers == Clients \cup Workers
Capacity == 2
Frames == 3
VARIABLES opened, closed, queue, peer, posted, taken, released, completed, shot
vars == <<opened, closed, queue, peer, posted, taken, released, completed, shot>>
live == opened \ closed
Unpaired == {c \in Clients \cap live : peer[c] = 0}
HasPair(c) == c \in live /\ peer[c] \in live
Remove(q,c) == SelectSeq(q, LAMBDA v : v # c)

Init ==
    /\ opened = {} /\ closed = {} /\ queue = <<>>
    /\ peer = [p \in Peers |-> 0]
    /\ posted = [c \in Clients |-> 0]
    /\ taken = [c \in Clients |-> 0]
    /\ released = {}
    /\ completed = [c \in Clients |-> 0]
    /\ shot = <<0, 0>>

Open(c) ==
    /\ c \notin opened
    /\ opened' = opened \cup {c}
    /\ queue' = Append(queue, c)
    /\ UNCHANGED <<closed, peer, posted, taken, released, completed, shot>>

Pair(w) ==
    /\ w \notin opened /\ queue # <<>>
    /\ LET c == Head(queue) IN peer' = [peer EXCEPT ![c] = w, ![w] = c]
    /\ opened' = opened \cup {w}
    /\ queue' = Tail(queue)
    /\ UNCHANGED <<closed, posted, taken, released, completed, shot>>

Close(p) ==
    /\ p \in live
    /\ closed' = closed \cup {p}
    /\ queue' = Remove(queue, p)
    /\ UNCHANGED <<opened, peer, posted, taken, released, completed, shot>>

\* Mappings may survive closing either end. Release represents the final
\* mapping reference disappearing, after which a fresh VM object can be used.
Release(c) ==
    /\ c \in closed \ released /\ peer[c] \notin live
    /\ released' = released \cup {c}
    /\ UNCHANGED <<opened, closed, queue, peer, posted, taken, completed, shot>>

Post(c) ==
    /\ HasPair(c) /\ posted[c] < Frames /\ posted[c] - taken[c] < Capacity
    /\ posted' = [posted EXCEPT ![c] = @ + 1]
    /\ UNCHANGED <<opened, closed, queue, peer, taken, released, completed, shot>>

Read(c) ==
    /\ HasPair(c) /\ posted[c] > taken[c]
    /\ taken' = [taken EXCEPT ![c] = @ + 1]
    /\ UNCHANGED <<opened, closed, queue, peer, posted, released, completed, shot>>

Present(c) ==
    /\ HasPair(c) /\ taken[c] > completed[c]
    /\ completed' = [completed EXCEPT ![c] = taken[c]]
    /\ UNCHANGED <<opened, closed, queue, peer, posted, taken, released, shot>>

Capture(c) ==
    /\ completed[c] > 0 /\ shot = <<0, 0>>
    /\ shot' = <<c, completed[c]>>
    /\ UNCHANGED <<opened, closed, queue, peer, posted, taken, released, completed>>

Done == live = {} /\ Clients \subseteq released
Next ==
    \/ \E c \in Clients : Open(c) \/ Release(c) \/ Post(c) \/ Read(c) \/ Present(c) \/ Capture(c)
    \/ \E p \in Peers : Close(p)
    \/ \E w \in Workers : Pair(w)
    \/ Done /\ UNCHANGED vars

Spec == Init /\ [][Next]_vars /\ WF_vars(~Done /\ Next)

TypeOK ==
    /\ closed \subseteq opened /\ opened \subseteq Peers
    /\ peer \in [Peers -> Peers \cup {0}] /\ released \subseteq Clients
    /\ posted \in [Clients -> 0..Frames] /\ taken \in [Clients -> 0..Frames]
    /\ completed \in [Clients -> 0..Frames]
QueueDiscipline ==
    /\ {queue[i] : i \in DOMAIN queue} = Unpaired
    /\ Len(queue) = Cardinality(Unpaired)
Exclusive ==
    /\ \A c \in Clients : peer[c] # 0 => (peer[c] \in Workers /\ peer[peer[c]] = c)
    /\ \A w \in Workers \cap opened : peer[w] \in Clients /\ peer[peer[w]] = w
MappingLifetime == \A c \in released : c \in closed /\ peer[c] \notin live
Bounded == \A c \in Clients : completed[c] <= taken[c] /\ taken[c] <= posted[c]
                              /\ posted[c] <= taken[c] + Capacity
Published == shot = <<0, 0>> \/ (\E c \in Clients : shot[1] = c /\ shot[2] \in 1..completed[c])
Recovery == <>Done
=============================================================================
