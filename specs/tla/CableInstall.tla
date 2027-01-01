-------------------------- MODULE CableInstall --------------------------
EXTENDS Naturals
CONSTANTS EspParts, SystemParts, SegmentPages, SystemPages, DataFirst, LogPages
VARIABLES entry, target, scenario, phase, done, bound, synced, formats, cmd
fixed == <<entry, target, scenario>>
state == <<phase, done, bound, synced, formats, cmd>>
vars == <<fixed, state>>

\* V2 starts at StorageInstall.Published, with the complete System and
\* CABLE.RDY. The two USB bootstraps publish CABLE.IDX before streaming.
Direct == entry = "V2"
Ram == entry \in {"Sahara", "UEFI"}
Tables == {"Backup", "Primary"}
Bootstrap == Tables \cup {"Clear", "EFI"}
System == {"Head", "Body", "Tail"}
Txn == {"Clear", "Prepare", "Seal", "Finish"}
Volume == {"Header", "Format"}
Files == {"Rename", "Consume", "Delete"}
Recovery == {"Prepare", "Header", "Format", "Seal", "Consume", "Finish", "Delete"}
Usb == Bootstrap \cup System \cup {"Rename"} \cup (IF Ram THEN {"EFIRest"} ELSE {})
Writes == Recovery \cup (IF Direct THEN {} ELSE Usb)
Terminal == {"Boot", "Stopped"}
fault == scenario[1]
site == scenario[2]
Cases ==
  ({"OK", "BothMarkers", "WrongParent", "BadIndex", "ForeignJob", "BadGPT"} \X {"Loader"})
  \cup ({"Changed", "Failed"} \X Writes)
  \cup ({"Cut"} \X {"Prepare", "Format", "Consume", "Finish"})
  \cup {<<"BadTemplate", "Seal">>, <<"WrongNXSB", "Finish">>, <<"Overrun", "Format">>,
         <<"Alias", "Header">>, <<"Shift", "Prepare">>}
  \cup IF Direct THEN {} ELSE
       {<<"Unavailable", "Start">>, <<"WrongDisk", "Selected">>, <<"WrongSession", "Reconnect">>,
        <<"WrongStorage", "Reconnect">>, <<"BadChunk", "Body">>, <<"SyncFailed", "Sync">>}

Scale == 4096 \div target.sector
Table == 16384 \div target.sector
LogFirst == (target.count \div (256 * Scale) - 1) * 256 - LogPages
First == 256 + EspParts * SegmentPages
LastPart == First + (SystemParts - 1) * SegmentPages
Span(lo, hi) == [first |-> lo, limit |-> hi]
Pages(lo, hi) == Span(lo * Scale, hi * Scale)
Data == Pages(DataFirst, LogFirst)
RecordPage == Pages(DataFirst - 1, DataFirst)
Esp == Pages(256, First)
\* File operations have the ESP as their envelope. Format summarizes
\* filesystem IO inside the exact Data grant, never a full-volume erase.
Range(op) ==
  CASE op \in Txn -> RecordPage
    [] op = "Header" -> Pages(DataFirst, DataFirst + 1)
    [] op = "Format" -> Data
    [] op = "EFIRest" -> Pages(256 + SegmentPages, First)
    [] op = "EFI" /\ Ram -> Pages(256, 256 + SegmentPages)
    [] op \in Files \/ (op = "EFI" /\ ~Ram) -> Esp
    [] op = "Backup" -> Span(target.count - Table - 1, target.count)
    [] op = "Primary" -> Span(0, Table + 2)
    [] op = "Head" -> Pages(First, First + SegmentPages)
    [] op = "Body" -> Pages(First + SegmentPages, LastPart)
    [] op = "Tail" -> Pages(LastPart, First + SystemPages)
Request ==
  CASE site = phase /\ fault = "Overrun" -> [Data EXCEPT !.limit = @ + 1]
    [] site = phase /\ fault = "Alias" -> RecordPage
    [] site = phase /\ fault = "Shift" -> Pages(DataFirst - 2, DataFirst - 1)
    [] OTHER -> Range(phase)

\* A later successful operation supersedes the preceding state of the
\* same page or file. Earlier receipts remain available to the invariants.
Job ==
  IF "Finish" \in done THEN "Empty"
  ELSE IF "Seal" \in done THEN "READY"
  ELSE IF "Prepare" \in done THEN "PREPARED"
  ELSE IF "Clear" \in done THEN "Empty" ELSE "Unknown"
Marker ==
  IF "Delete" \in done THEN "Absent"
  ELSE IF "Consume" \in done THEN "Consumed"
  ELSE IF Direct \/ "Rename" \in done THEN "RDY"
  ELSE IF "EFI" \in done THEN "IDX" ELSE "Absent"
Init ==
  /\ entry \in {"Sahara", "UEFI", "Firehose", "V2"}
  /\ target \in {[bus |-> "UFS", unit |-> 0, sector |-> 4096, count |-> DataFirst + LogPages + 781],
                 [bus |-> "J3", unit |-> 1, sector |-> 512, count |-> (DataFirst + LogPages + 512) * 8 + 1],
                 [bus |-> "J3", unit |-> 7, sector |-> 4096, count |-> DataFirst + LogPages + 1024]}
  /\ scenario \in Cases
  /\ phase = IF Direct THEN "Loader" ELSE "Start"
  /\ done = IF Direct THEN Bootstrap \cup System ELSE {}
  /\ synced = Direct /\ bound = FALSE /\ formats = 0
  /\ cmd = [op |-> "None", span |-> Span(0, 0)]
Move(p) == phase' = p /\ UNCHANGED <<done, bound, synced, formats, cmd>>
Stop == Move("Stopped")
Begin ==
  \/ /\ phase = "Start"
     /\ IF fault = "Unavailable" THEN Stop
        ELSE CASE entry = "Sahara" -> Move("SaharaDone")
               [] entry = "UEFI" -> Move("RAM")
               [] OTHER -> Move("Selected")
  \/ /\ phase = "SaharaDone" /\ Move("RAM")
  \/ /\ phase = "RAM" /\ Move("Selected")
  \/ /\ phase = "Selected" /\ IF fault = "WrongDisk" THEN Stop ELSE Move("Plan")
  \/ /\ phase = "Plan" /\ Move(IF Ram THEN "EFIRest" ELSE "Clear")
Loader ==
  /\ phase = "Loader"
  /\ IF fault \in {"BothMarkers", "WrongParent", "BadIndex", "BadGPT"} THEN Stop
     ELSE IF Marker = "IDX" THEN Move("Reconnect")
     ELSE IF fault = "ForeignJob" \/ Job = "PREPARED" THEN Stop
     ELSE CASE Marker = "Consumed" -> Move(IF Job = "READY" THEN "Finish" ELSE "Delete")
            [] Marker = "RDY" /\ Job = "Empty" -> Move("Prepare")
            [] Marker = "RDY" /\ Job = "READY" -> Move("Consume")
            [] OTHER -> Stop
Connect ==
  /\ phase = "Reconnect"
  /\ IF fault \in {"WrongSession", "WrongStorage"} THEN Stop
     ELSE /\ phase' = "Head" /\ bound' = TRUE /\ UNCHANGED <<done, synced, formats, cmd>>
Sync ==
  /\ phase = "Sync"
  /\ IF fault = "SyncFailed" THEN Stop
     ELSE /\ phase' = "Rename" /\ synced' = TRUE /\ UNCHANGED <<done, bound, formats, cmd>>

Issue ==
  /\ phase \in Writes
  /\ IF Request # Range(phase) \/ (site = phase /\ fault \in {"Changed", "BadChunk", "BadTemplate", "WrongNXSB"})
     THEN Stop
     ELSE /\ phase' = "Complete" /\ cmd' = [op |-> phase, span |-> Request]
          /\ formats' = IF phase = "Format" THEN formats + 1 ELSE formats
          /\ UNCHANGED <<done, bound, synced>>
After == [EFIRest |-> "Clear", Clear |-> "EFI", EFI |-> "Backup", Backup |-> "Primary", Primary |-> "Loader",
          Head |-> "Body", Body |-> "Tail", Tail |-> "Sync", Rename |-> "Loader",
          Prepare |-> "Header", Header |-> "Format", Format |-> "Seal", Seal |-> "Loader",
          Consume |-> "Finish", Finish |-> "Delete", Delete |-> "Boot"]
\* A cut follows a successful operation. Only a consumed marker can
\* retire READY or be deleted after a cut between FINISH and deletion.
Complete ==
  /\ phase = "Complete"
  /\ IF site = cmd.op /\ fault = "Failed" THEN Stop
     ELSE /\ phase' = IF site = cmd.op /\ fault = "Cut" THEN "Loader" ELSE After[cmd.op]
          /\ done' = done \cup {cmd.op} /\ UNCHANGED <<bound, synced, formats, cmd>>
Next ==
  /\ UNCHANGED fixed
  /\ \/ Begin \/ Loader \/ Connect \/ Sync \/ Issue \/ Complete
     \/ /\ phase \in Terminal /\ UNCHANGED state
Spec == Init /\ [][Next]_vars /\ WF_vars(Next)

Safe ==
  /\ phase \in Terminal \cup Writes \cup {"Start", "SaharaDone", "RAM", "Selected", "Plan",
                                         "Loader", "Reconnect", "Sync", "Complete"}
  /\ Range("Tail").limit + 1024 * Scale = Data.first /\ Data.first < Data.limit
  /\ Range("Backup").limit = target.count /\ (LogFirst + LogPages) * Scale <= Range("Backup").first
  /\ (IF target.bus = "UFS" THEN target.unit = 0 /\ target.sector = 4096
      ELSE target.bus = "J3" /\ target.unit > 0)
WriteBoundary ==
  phase = "Complete" =>
    /\ cmd.op \in Writes /\ cmd.span = Range(cmd.op) /\ cmd.span.first < cmd.span.limit
    /\ ~(site = cmd.op /\ fault = "Changed")
    /\ (cmd.op \in Txn => cmd.span = Span(Data.first - Scale, Data.first))
    /\ (cmd.op \in Volume => Data.first <= cmd.span.first /\ cmd.span.limit <= Data.limit)
    /\ (cmd.op \in System => cmd.span.first >= Esp.limit /\ cmd.span.limit <= (First + SystemPages) * Scale)
    /\ (cmd.op \in Files => cmd.span = Esp)
    /\ (Direct => cmd.op \in Recovery)
Publication ==
  /\ ("Primary" \in done => "Backup" \in done)
  /\ ("Backup" \in done => {"EFI", "Clear"} \subseteq done)
  /\ (Ram /\ "Clear" \in done => "EFIRest" \in done)
  /\ (phase = "Loader" => Bootstrap \subseteq done)
  /\ (phase = "Complete" /\ cmd.op = "Primary" => "Backup" \in done)
Handoff ==
  /\ (bound => ~Direct /\ Bootstrap \subseteq done /\ fault \notin {"WrongSession", "WrongStorage"})
  /\ (Direct => ~bound /\ "Rename" \notin done /\ Marker # "IDX")
  /\ (phase = "Complete" /\ cmd.op \in System => Marker = "IDX" /\ bound)
  /\ (synced => System \subseteq done /\ fault # "SyncFailed")
  /\ (Marker \in {"RDY", "Consumed"} => synced)
  /\ (phase = "Complete" /\ cmd.op \in Recovery =>
       synced /\ Bootstrap \cup System \subseteq done /\ Marker \in {"RDY", "Consumed"}
       /\ fault \notin {"WrongParent", "BadIndex", "BothMarkers", "ForeignJob", "BadGPT"})
FinishOnce ==
  /\ formats \in 0..1
  /\ (phase = "Complete" =>
       /\ (cmd.op = "Prepare" => Marker = "RDY" /\ Job = "Empty" /\ formats = 0)
       /\ (cmd.op \in Volume => Job = "PREPARED" /\ Marker = "RDY")
       /\ (cmd.op = "Format" => "Header" \in done)
       /\ (cmd.op = "Seal" => "Format" \in done /\ fault # "BadTemplate")
       /\ (cmd.op = "Consume" => Marker = "RDY" /\ Job = "READY")
       /\ (cmd.op = "Finish" => Job = "READY" /\ Marker = "Consumed" /\ fault # "WrongNXSB")
       /\ (cmd.op = "Delete" => Job = "Empty" /\ Marker = "Consumed"))
  /\ (phase = "Boot" => Job = "Empty" /\ Marker = "Absent" /\ formats = 1 /\ Recovery \subseteq done)
WriteOrder ==
  [][ /\ (phase' = "Complete" => cmd'.op = phase)
      /\ (done' # done => phase = "Complete" /\ done' = done \cup {cmd.op})
      /\ (synced' # synced => phase = "Sync")
      /\ (formats' # formats => phase = "Format" /\ phase' = "Complete")
      /\ (phase' = "Boot" => phase = "Complete" /\ cmd.op = "Delete")
    ]_vars
Expected == IF fault = "OK" \/ (fault = "Cut" /\ site \in {"Consume", "Finish"}) THEN "Boot" ELSE "Stopped"
Resolves ==
  /\ <>(phase = Expected)
  /\ (site \in Writes => <>(phase = site))
  /\ (fault = "Cut" => <>(phase = "Loader" /\ site \in done))
  /\ (fault = "OK" /\ ~Direct => <>(phase = "Reconnect") /\ <>(phase = "Sync"))
  /\ (Expected = "Boot" => <>(phase = "Loader" /\ Job = "READY"))
=============================================================================
