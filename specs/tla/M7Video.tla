------------------------------ MODULE M7Video ------------------------------
EXTENDS Naturals, FiniteSets

\* Two distinguishable pictures per codec abstract the twelve real time stamps.
\* Completions may race or arrive out of order. Cancel retains every DMA slot
\* still owned by the firmware until the device confirms completion or quiesces.
Frames == {"A", "B"}
Codecs == {"avc", "hevc"}
Jobs == Codecs \X Frames
VARIABLES phase, mapped, issued, compressed, decoded, checked, failed
vars == <<phase, mapped, issued, compressed, decoded, checked, failed>>
Pending == issued \ decoded

Init ==
    /\ phase = "Start" /\ mapped = FALSE /\ failed = FALSE
    /\ issued = {} /\ compressed = {} /\ decoded = {} /\ checked = {}

Start ==
    /\ phase = "Start"
    /\ phase' = "Mapped" /\ mapped' = TRUE
    /\ UNCHANGED <<issued, compressed, decoded, checked, failed>>

Ready ==
    /\ phase = "Mapped"
    /\ phase' = "Run"
    /\ UNCHANGED <<mapped, issued, compressed, decoded, checked, failed>>

Submit ==
    /\ phase = "Run"
    /\ \E j \in Jobs \ issued : issued' = issued \cup {j}
    /\ UNCHANGED <<phase, mapped, compressed, decoded, checked, failed>>

Encode ==
    /\ phase = "Run"
    /\ \E j \in issued \ compressed : compressed' = compressed \cup {j}
    /\ UNCHANGED <<phase, mapped, issued, decoded, checked, failed>>

Decode ==
    /\ phase = "Run"
    /\ \E j \in compressed \ decoded : decoded' = decoded \cup {j}
    /\ UNCHANGED <<phase, mapped, issued, compressed, checked, failed>>

Verify ==
    /\ phase = "Run"
    /\ \E j \in decoded \ checked : checked' = checked \cup {j}
    /\ UNCHANGED <<phase, mapped, issued, compressed, decoded, failed>>

\* Firmware, transport, hardware selection, duplicate callback or pixel error.
Fail ==
    /\ phase \in {"Mapped", "Run"}
    /\ phase' = "Drain" /\ failed' = TRUE
    /\ UNCHANGED <<mapped, issued, compressed, decoded, checked>>

Finish ==
    /\ phase = "Run" /\ checked = Jobs
    /\ phase' = "Drain"
    /\ UNCHANGED <<mapped, issued, compressed, decoded, checked, failed>>

Close ==
    /\ phase = "Drain"
    /\ phase' = IF Pending # {} THEN "Retained" ELSE "Closed"
    /\ mapped' = (Pending # {})
    /\ UNCHANGED <<issued, compressed, decoded, checked, failed>>

Done == phase \in {"Retained", "Closed"}
Next == Start \/ Ready \/ Submit \/ Encode \/ Decode \/ Verify \/ Finish \/ Fail \/ Close
        \/ (Done /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)
Ownership == (Pending # {} => mapped) /\ (phase = "Retained" => failed /\ mapped)
Order == checked \subseteq decoded /\ decoded \subseteq compressed /\ compressed \subseteq issued /\ issued \subseteq Jobs
Acceptance == Done /\ ~failed => phase = "Closed" /\ checked = Jobs /\ ~mapped
Resolves == <>Done
=============================================================================
