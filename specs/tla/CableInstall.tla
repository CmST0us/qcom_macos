-------------------------- MODULE CableInstall --------------------------
EXTENDS Naturals
CONSTANTS EspParts, SystemParts
VARIABLES entry, phase, esp, backup, primary, bound, chunks, synced, job, formats
vars == <<entry, phase, esp, backup, primary, bound, chunks, synced, job, formats>>

\* An EFI loaded by UEFI and a confirmed Sahara handoff converge at RAM.
\* Missing board firmware has a stop outcome. No storage fallback is implicit.
Init == /\ entry \in {"Sahara", "UEFI", "Firehose"}
        /\ phase = "Start" /\ esp = 0 /\ backup = FALSE /\ primary = FALSE
        /\ bound = FALSE /\ chunks = 0 /\ synced = FALSE /\ job = "Empty" /\ formats = 0
Move(s, t) == /\ phase = s /\ phase' = t
              /\ UNCHANGED <<entry, esp, backup, primary, bound, chunks, synced, job, formats>>

Begin == \/ /\ entry = "Sahara"
            /\ (Move("Start", "SaharaDone") \/ Move("SaharaDone", "RAM"))
         \/ /\ entry = "UEFI" /\ Move("Start", "RAM")
         \/ /\ entry = "Firehose" /\ Move("Start", "Selected")
         \/ Move("RAM", "Selected")
         \/ Move("Selected", "Plan")
Receive == /\ phase = "Plan" /\ esp < EspParts
           /\ esp' = esp + 1
           /\ phase' = IF esp' = EspParts THEN "ESP" ELSE "Plan"
           /\ UNCHANGED <<entry, backup, primary, bound, chunks, synced, job, formats>>
Publish == \/ /\ phase = "ESP" /\ esp = EspParts /\ backup' = TRUE /\ phase' = "Backup"
              /\ UNCHANGED <<entry, esp, primary, bound, chunks, synced, job, formats>>
           \/ /\ phase = "Backup" /\ backup /\ primary' = TRUE /\ phase' = "Reconnect"
              /\ UNCHANGED <<entry, esp, backup, bound, chunks, synced, job, formats>>
\* Only the writer on the chosen medium carrying the staged session can bind.
Connect == /\ phase = "Reconnect" /\ primary /\ bound' = TRUE /\ phase' = "IDX"
           /\ UNCHANGED <<entry, esp, backup, primary, chunks, synced, job, formats>>
Stream == /\ phase = "IDX" /\ bound /\ chunks < SystemParts
          /\ chunks' = chunks + 1
          /\ UNCHANGED <<entry, phase, esp, backup, primary, bound, synced, job, formats>>
Sync == /\ phase = "IDX" /\ chunks = SystemParts /\ synced' = TRUE /\ phase' = "RDY"
        /\ UNCHANGED <<entry, esp, backup, primary, bound, chunks, job, formats>>
Format == /\ phase = "RDY" /\ synced /\ job = "Empty"
          /\ job' = "Prepared" /\ formats' = formats + 1
          /\ UNCHANGED <<entry, phase, esp, backup, primary, bound, chunks, synced>>
Seal == /\ phase = "RDY" /\ job = "Prepared" /\ job' = "Ready"
        /\ UNCHANGED <<entry, phase, esp, backup, primary, bound, chunks, synced, formats>>
Consume == /\ job = "Ready" /\ Move("RDY", "Consumed")
Finish == /\ phase = "Consumed" /\ job = "Ready" /\ job' = "Empty"
          /\ UNCHANGED <<entry, phase, esp, backup, primary, bound, chunks, synced, formats>>
\* After a restart a consumed marker can only retire the job or be deleted.
Boot == /\ job = "Empty" /\ Move("Consumed", "Boot")
Terminal == phase \in {"Boot", "Stopped"}
Next == \/ Begin \/ Receive \/ Publish \/ Connect \/ Stream \/ Sync
        \/ Format \/ Seal \/ Consume \/ Finish \/ Boot
        \/ /\ ~Terminal /\ Move(phase, "Stopped")
        \/ /\ Terminal /\ UNCHANGED vars

Safe == /\ esp \in 0..EspParts /\ chunks \in 0..SystemParts
        /\ (backup => esp = EspParts) /\ (primary => backup)
        /\ (bound => primary) /\ (chunks > 0 => bound)
        /\ (synced => chunks = SystemParts)
        /\ formats \in 0..1 /\ (formats > 0 => synced)
        /\ (job # "Empty" => formats = 1)
        /\ (phase = "Boot" => job = "Empty" /\ formats = 1)
Spec == Init /\ [][Next]_vars
=============================================================================
