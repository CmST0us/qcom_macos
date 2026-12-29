------------------------------ MODULE M7Video ------------------------------
EXTENDS Naturals, FiniteSets

\* Two distinguishable pictures per codec abstract the short and 600-frame runs.
\* Completions may race or arrive out of order. Cancel retains every DMA slot
\* still owned by the firmware until the device confirms completion or quiesces.
Frames == {"A", "B"}
Codecs == {"avc", "hevc"}
Jobs == Codecs \X Frames
VARIABLES phase, mapped, issued, returned, compressed, decoded, checked, failed
vars == <<phase, mapped, issued, returned, compressed, decoded, checked, failed>>
Pending == issued \ decoded

Init ==
    /\ phase = "Start" /\ mapped = FALSE /\ failed = FALSE
    /\ issued = {} /\ returned = {} /\ compressed = {} /\ decoded = {} /\ checked = {}

Start ==
    /\ phase = "Start"
    /\ phase' = "Mapped" /\ mapped' = TRUE
    /\ UNCHANGED <<issued, returned, compressed, decoded, checked, failed>>

\* The guest may set the rate after receiving the pixel layout.
Configure ==
    /\ phase = "Mapped"
    /\ phase' = "Configured"
    /\ UNCHANGED <<mapped, issued, returned, compressed, decoded, checked, failed>>

Ready ==
    /\ phase = "Configured"
    /\ phase' = "Run"
    /\ UNCHANGED <<mapped, issued, returned, compressed, decoded, checked, failed>>

Submit ==
    /\ phase = "Run"
    /\ \E j \in Jobs \ issued : issued' = issued \cup {j}
    /\ UNCHANGED <<phase, mapped, returned, compressed, decoded, checked, failed>>

\* A coded picture can arrive while the firmware still reads its source.
ReturnRaw ==
    /\ phase = "Run"
    /\ \E j \in issued \ returned : returned' = returned \cup {j}
    /\ UNCHANGED <<phase, mapped, issued, compressed, decoded, checked, failed>>

Encode ==
    /\ phase = "Run"
    /\ \E j \in issued \ compressed : compressed' = compressed \cup {j}
    /\ UNCHANGED <<phase, mapped, issued, returned, decoded, checked, failed>>

Decode ==
    /\ phase = "Run"
    /\ \E j \in (returned \cap compressed) \ decoded : decoded' = decoded \cup {j}
    /\ UNCHANGED <<phase, mapped, issued, returned, compressed, checked, failed>>

Verify ==
    /\ phase = "Run"
    /\ \E j \in decoded \ checked : checked' = checked \cup {j}
    /\ UNCHANGED <<phase, mapped, issued, returned, compressed, decoded, failed>>

\* Firmware, transport, hardware selection, duplicate callback or pixel error.
Fail ==
    /\ phase \in {"Mapped", "Configured", "Run"}
    /\ phase' = "Drain" /\ failed' = TRUE
    /\ UNCHANGED <<mapped, issued, returned, compressed, decoded, checked>>

Finish ==
    /\ phase = "Run" /\ checked = Jobs
    /\ phase' = "Drain"
    /\ UNCHANGED <<mapped, issued, returned, compressed, decoded, checked, failed>>

Close ==
    /\ phase = "Drain"
    /\ phase' = IF Pending # {} THEN "Retained" ELSE "Closed"
    /\ mapped' = (Pending # {})
    /\ UNCHANGED <<issued, returned, compressed, decoded, checked, failed>>

Done == phase \in {"Retained", "Closed"}
Next == Start \/ Configure \/ Ready \/ Submit \/ ReturnRaw \/ Encode \/ Decode \/ Verify \/ Finish \/ Fail \/ Close
        \/ (Done /\ UNCHANGED vars)
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)
Ownership == (Pending # {} => mapped) /\ (phase = "Retained" => failed /\ mapped)
Order == /\ checked \subseteq decoded /\ decoded \subseteq (compressed \cap returned)
         /\ (compressed \cup returned) \subseteq issued /\ issued \subseteq Jobs
Acceptance == Done /\ ~failed => phase = "Closed" /\ checked = Jobs /\ ~mapped
Resolves == <>Done
=============================================================================
