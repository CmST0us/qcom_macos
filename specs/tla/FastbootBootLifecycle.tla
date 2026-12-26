----------------------- MODULE FastbootBootLifecycle -----------------------
EXTENDS Naturals

\* One FunctionFS boot transaction after the original USB entry, followed by
\* arbitrarily many ordinary boots. ACK delivery varies independently.
Layouts == {"DualBootDev", "StandaloneEDL"}
DefaultBoot(l) == IF l = "DualBootDev" THEN "Ubuntu" ELSE "AutoBoot"
Normal == {"Ubuntu", "AutoBoot"}
Images == [format : {"Android", "RawXNU"}, kernel : {"A", "B"}]
Chunks == 2
Dir == "EFI/Q8B"
Installed == [kernel |-> "Original", sidecars |-> "ESP"]

Rejected == {"Empty", "Partial", "Disconnect", "BadMachO", "Compress",
             "ShortWrite", "Sync", "TempReadback", "Abort", "Rename"}
AndroidErrors == {"BadHeader", "ExtraPayload"}
NextErrors == {"WriteNext", "ReadNext", "WrongNext"}
PreCommit == Rejected \cup AndroidErrors \cup NextErrors
LoadErrors == {"ReadFile", "Delete", "StillPresent", "ReopenError", "BadPayload",
               "Decompress", "Length", "CRC", "InvalidXNU", "MountVolume"}
Cases(l, f) ==
  Rejected \cup LoadErrors \cup {"OK", "USBFlag", "DarwinRead", "BootReturn", "Panic"}
  \cup (IF l = "DualBootDev" THEN NextErrors ELSE {})
  \cup (IF f = "Android" THEN AndroidErrors ELSE {})

Linux == {"FunctionFS", "Parse", "Compress", "Write", "Sync", "TempReadback", "WriteNext",
          "ReadNext", "Rename", "Reply", "Reject"}
Executed == {"Jump", "Panic", "Running"}
WithVolume == {"DarwinBoot", "ReadKernel"} \cup Executed
Validated == {"MountVolume"} \cup WithVolume
Consumed == {"Decompress", "Validate"} \cup Validated
Firmware == {"Select", "Q8BStart", "USBRescue", "ReadFile", "Delete", "Reopen",
             "CheckAbsent", "Fallback"} \cup Consumed
NoTemp == [dir |-> "None", kernel |-> "None", state |-> "None"]
EmptyTx == [chunks |-> 0, parsed |-> "None", temp |-> NoTemp]
NoVolume == [kernel |-> "None", sidecars |-> "None"]
EmptyLoad == [packed |-> "None", deleted |-> FALSE, reopen |-> "Unchecked",
              decoded |-> "None", lengthOK |-> FALSE, crcOK |-> FALSE,
              volume |-> NoVolume, readChunks |-> 0]

VARIABLES layout, image, fault, esp, bootOrder, autoBoot, phase,
          tx, nv, fbboot, reply, usbFlag, load, attempts, received

scenario == <<layout, image, fault>>
defaults == <<esp, bootOrder, autoBoot>>
handoff == <<load, attempts, received>>
vars == <<scenario, defaults, phase, tx, nv, fbboot, reply, usbFlag, handoff>>

TypeOK ==
  /\ layout \in Layouts /\ image \in Images /\ fault \in Cases(layout, image.format)
  /\ phase \in Linux \cup Firmware \cup Normal \cup {"ColdReset"}
  /\ bootOrder \in Normal /\ autoBoot \in BOOLEAN /\ usbFlag \in BOOLEAN
  /\ nv \in [next : {"None", "000A"}, writes : 0..2, read : {"None", "000A", "Error"}]
  /\ reply \in {"None", "Pending", "OKAY", "Lost"}
  /\ LET ids == {"None", "A", "B", "Original", "Corrupt"}
         volumes == [kernel : ids, sidecars : {"None", "ESP"}]
     IN /\ esp \in volumes /\ fbboot \in ids /\ received \in ids /\ attempts \in 0..2
        /\ tx \in [chunks : 0..Chunks, parsed : ids,
                   temp : [dir : {"None", Dir}, kernel : ids,
                           state : {"None", "Prefix", "Full", "Synced", "Verified"}]]
        /\ load \in [packed : ids, deleted : BOOLEAN,
                     reopen : {"Unchecked", "EFI_NOT_FOUND", "StillPresent", "ReadError"},
                     decoded : ids, lengthOK : BOOLEAN, crcOK : BOOLEAN,
                     volume : volumes, readChunks : 0..Chunks]

Init ==
  /\ layout \in Layouts /\ image \in Images /\ fault \in Cases(layout, image.format)
  /\ esp = Installed /\ bootOrder = DefaultBoot(layout) /\ autoBoot = (layout = "StandaloneEDL")
  /\ phase = "FunctionFS" /\ tx = EmptyTx
  /\ nv = [next |-> "None", writes |-> 0, read |-> "None"]
  /\ fbboot = "None" /\ reply = "None" /\ usbFlag = FALSE
  /\ load = EmptyLoad /\ attempts = 0 /\ received = "None"

Reject ==
  /\ phase' = "Reject"
  /\ tx' = [EmptyTx EXCEPT !.temp = tx.temp]

\* No transfer, an interrupted transfer, and disconnect with a full buffer
\* all discard the download. Parse extracts only the single ARM64 Mach-O.
Prepare ==
  /\ UNCHANGED <<nv, fbboot, reply, usbFlag>>
  /\ \/ /\ phase = "FunctionFS"
        /\ IF fault = "Empty" \/ (fault = "Partial" /\ tx.chunks = 1)
              \/ (fault = "Disconnect" /\ tx.chunks = Chunks)
           THEN Reject
           ELSE IF tx.chunks < Chunks
                THEN /\ UNCHANGED phase /\ tx' = [tx EXCEPT !.chunks = @ + 1]
                ELSE /\ phase' = "Parse" /\ UNCHANGED tx
     \/ /\ phase = "Parse"
        /\ IF fault \in AndroidErrors \cup {"BadMachO"}
           THEN Reject
           ELSE /\ phase' = "Compress" /\ tx' = [tx EXCEPT !.parsed = image.kernel]
     \/ /\ phase = "Compress"
        /\ IF fault = "Compress"
           THEN Reject
           ELSE /\ phase' = "Write"
                /\ tx' = [tx EXCEPT !.temp = [dir |-> Dir, kernel |-> tx.parsed, state |-> "Prefix"]]
     \/ /\ phase = "Write"
        /\ IF fault = "ShortWrite"
           THEN Reject
           ELSE /\ phase' = "Sync" /\ tx' = [tx EXCEPT !.temp.state = "Full"]
     \/ /\ phase = "Sync"
        /\ IF fault = "Sync"
           THEN Reject
           ELSE /\ phase' = "TempReadback" /\ tx' = [tx EXCEPT !.temp.state = "Synced"]
     \/ /\ phase = "TempReadback"
        /\ IF fault = "TempReadback"
           THEN Reject
           ELSE /\ phase' = IF autoBoot THEN "Rename" ELSE "WriteNext"
                /\ tx' = [tx EXCEPT !.temp.state = "Verified"]

\* A read error can leave a live BootNext, even after attempted rollback.
Arm ==
  /\ UNCHANGED <<tx, fbboot, reply, usbFlag>>
  /\ \/ /\ phase = "WriteNext"
        /\ nv' = [nv EXCEPT !.writes = @ + 1, !.next = IF fault = "WriteNext" THEN "None" ELSE "000A"]
        /\ phase' = IF fault = "WriteNext" THEN "Reject" ELSE "ReadNext"
     \/ /\ phase = "ReadNext"
        /\ nv' = [nv EXCEPT !.read = CASE fault = "ReadNext" -> "Error"
                                        [] fault = "WrongNext" -> "None"
                                        [] OTHER -> nv.next]
        /\ phase' = IF nv'.read = "000A" THEN "Rename" ELSE "Reject"

\* Atomic same-directory rename publishes FBBOOT.TMP as FBBOOT.LZ4 before
\* boot OKAY. A lost reply leaves the same published request and cold reset.
Publish ==
  /\ UNCHANGED <<nv, usbFlag>>
  /\ \/ /\ phase = "Rename"
        /\ IF fault \in {"Abort", "Rename"}
           THEN /\ Reject /\ UNCHANGED <<fbboot, reply>>
           ELSE /\ phase' = "Reply" /\ fbboot' = tx.temp.kernel
                /\ tx' = EmptyTx /\ reply' = "Pending"
     \/ /\ phase = "Reply"
        /\ phase' = "ColdReset" /\ reply' \in {"OKAY", "Lost"}
        /\ UNCHANGED <<tx, fbboot>>

\* Abstract the rejected session's eventual idle timeout or explicit reboot.
\* Removing FBBOOT.TMP and rolling back BootNext can fail independently.
Abandon ==
  /\ phase = "Reject" /\ phase' = "ColdReset"
  /\ tx' \in {EmptyTx, [EmptyTx EXCEPT !.temp = tx.temp]}
  /\ nv' \in {nv, [nv EXCEPT !.next = "None"]}
  /\ UNCHANGED <<fbboot, reply, usbFlag>>

LinuxStep ==
  /\ UNCHANGED <<scenario, defaults, handoff>>
  /\ (Prepare \/ Arm \/ Publish \/ Abandon)

SelectBoot ==
  /\ UNCHANGED <<fbboot, handoff>>
  /\ \/ /\ phase = "Select"
        /\ phase' = IF nv.next = "000A" \/ autoBoot THEN "Q8BStart" ELSE bootOrder
        /\ nv' = [nv EXCEPT !.next = "None"] /\ UNCHANGED usbFlag
     \/ /\ phase = "Q8BStart"
        /\ phase' = CASE usbFlag -> "USBRescue"
                       [] ~usbFlag /\ fbboot # "None" -> "ReadFile"
                       [] OTHER -> bootOrder
        /\ usbFlag' = FALSE /\ UNCHANGED nv

\* Delete can report success and still leave the file. Only an explicit
\* EFI_NOT_FOUND on reopen confirms consumption, even for a failed read.
Consume ==
  /\ UNCHANGED <<nv, usbFlag, attempts, received>>
  /\ \/ /\ phase = "ReadFile" /\ phase' = "Delete"
        /\ load' = [load EXCEPT !.packed = IF fault = "ReadFile" THEN "None" ELSE fbboot]
        /\ UNCHANGED fbboot
     \/ /\ phase = "Delete" /\ phase' = "Reopen"
        /\ fbboot' \in CASE fault = "Delete" -> {fbboot, "None"}
                          [] fault = "StillPresent" -> {fbboot}
                          [] OTHER -> {"None"}
        /\ load' = [load EXCEPT !.deleted = (fault # "Delete")]
     \/ /\ phase = "Reopen" /\ phase' = "CheckAbsent"
        /\ load' = [load EXCEPT !.reopen = IF fault = "ReopenError" THEN "ReadError"
                                          ELSE IF fbboot = "None" THEN "EFI_NOT_FOUND" ELSE "StillPresent"]
        /\ UNCHANGED fbboot
     \/ /\ phase = "CheckAbsent"
        /\ phase' = IF load.deleted /\ load.reopen = "EFI_NOT_FOUND" /\ load.packed # "None"
                    THEN "Decompress" ELSE "Fallback"
        /\ UNCHANGED <<fbboot, load>>

\* The virtual volume overrides only kernel.macho. Record what DarwinBoot
\* actually read separately from making the call and jumping into XNU.
Launch ==
  /\ UNCHANGED <<nv, usbFlag, fbboot>>
  /\ \/ /\ phase = "Decompress"
        /\ IF fault \in {"BadPayload", "Decompress"}
           THEN /\ phase' = "Fallback" /\ UNCHANGED load
           ELSE /\ phase' = "Validate"
                /\ load' = [load EXCEPT !.decoded = IF fault = "CRC" THEN "Corrupt" ELSE load.packed,
                                        !.lengthOK = (fault # "Length"), !.crcOK = (fault # "CRC")]
        /\ UNCHANGED <<attempts, received>>
     \/ /\ phase = "Validate"
        /\ phase' = IF load.lengthOK /\ load.crcOK /\ fault # "InvalidXNU"
                    THEN "MountVolume" ELSE "Fallback"
        /\ UNCHANGED handoff
     \/ /\ phase = "MountVolume"
        /\ IF fault = "MountVolume"
           THEN /\ phase' = "Fallback" /\ UNCHANGED load
           ELSE /\ phase' = "DarwinBoot"
                /\ load' = [load EXCEPT !.volume = [kernel |-> load.decoded, sidecars |-> esp.sidecars]]
        /\ UNCHANGED <<attempts, received>>
     \/ /\ phase = "DarwinBoot" /\ phase' = "ReadKernel"
        /\ attempts' = attempts + 1 /\ load' = [load EXCEPT !.readChunks = 1]
        /\ UNCHANGED received
     \/ /\ phase = "ReadKernel"
        /\ UNCHANGED attempts
        /\ IF fault = "DarwinRead"
           THEN /\ phase' = "Fallback" /\ UNCHANGED <<load, received>>
           ELSE /\ phase' = IF fault = "BootReturn" THEN "Fallback" ELSE "Jump"
                /\ load' = [load EXCEPT !.readChunks = @ + 1]
                /\ received' = load.volume.kernel
     \/ /\ phase = "Jump"
        /\ phase' = IF fault = "Panic" THEN "Panic" ELSE "Running"
        /\ UNCHANGED handoff

\* Standalone can try the installed kernel immediately. If deletion failed,
\* removal of the residual file is assumed before a later cold selection.
NeedsCleanup == phase = "AutoBoot" /\ fbboot # "None"

BootStep ==
  /\ UNCHANGED <<scenario, defaults, tx, reply>>
  /\ \/ SelectBoot
     \/ Consume
     \/ Launch
     \/ /\ phase \in {"Fallback", "USBRescue"}
        /\ phase' = IF phase = "Fallback" /\ autoBoot THEN "AutoBoot" ELSE "Select"
        /\ load' = EmptyLoad
        /\ UNCHANGED <<nv, usbFlag, fbboot, attempts, received>>

\* A competing USB_FASTBOOT.FLAG is an external input at cold reset.
\* Successful kernels and normal boots may run forever.
Restart ==
  /\ phase \in {"ColdReset", "Panic", "Running"} \cup Normal
  /\ ~NeedsCleanup
  /\ phase' = "Select" /\ load' = EmptyLoad
  /\ usbFlag' = (phase = "ColdReset" /\ fault = "USBFlag")
  /\ UNCHANGED <<scenario, defaults, tx, nv, fbboot, reply, attempts, received>>

Cleanup ==
  /\ NeedsCleanup /\ fbboot' = "None"
  /\ UNCHANGED <<scenario, defaults, phase, tx, nv, reply, usbFlag, handoff>>

Next == LinuxStep \/ BootStep \/ Restart \/ Cleanup

Spec ==
  /\ Init /\ [][Next]_vars
  /\ WF_vars(LinuxStep)
  /\ WF_vars(BootStep)
  /\ WF_vars(phase = "ColdReset" /\ Restart)
  /\ WF_vars(phase = "Panic" /\ Restart)
  /\ WF_vars(Cleanup)

DefaultsPreserved ==
  /\ esp = Installed /\ bootOrder = DefaultBoot(layout)
  /\ autoBoot = (layout = "StandaloneEDL")
  /\ (phase \in Normal => phase = bootOrder)

CompleteDownload ==
  /\ (phase \notin Linux => tx.chunks = 0 /\ tx.parsed = "None")
  /\ (phase \notin Linux /\ tx.temp # NoTemp =>
        fbboot = "None" /\ reply = "None" /\ attempts = 0)
  /\ (phase = "Parse" => tx.chunks = Chunks)
  /\ (phase \in {"Compress", "Write", "Sync", "TempReadback", "WriteNext", "ReadNext", "Rename"}
      => tx.chunks = Chunks /\ tx.parsed = image.kernel)
  /\ (phase = "Sync" => tx.temp.state = "Full")
  /\ (phase = "TempReadback" => tx.temp.state = "Synced")
  /\ (phase \in {"WriteNext", "ReadNext", "Rename"} =>
        tx.temp = [dir |-> Dir, kernel |-> image.kernel, state |-> "Verified"])

OneShot ==
  /\ nv.writes <= 1 /\ attempts <= 1
  /\ (autoBoot => nv.writes = 0 /\ nv.next = "None")
  /\ (nv.next = "000A" => nv.writes = 1 /\ phase \in Linux \cup {"ColdReset", "Select"})
  /\ (reply # "None" /\ ~autoBoot => nv.writes = 1 /\ nv.read = "000A")
  /\ (phase = "ReadKernel" => attempts = 1 /\ received = "None")
  /\ (attempts > 0 => fbboot = "None" /\ nv.next = "None")

PublishOrder ==
  [][ /\ (phase' = "TempReadback" => phase = "Sync")
      /\ (phase' = "WriteNext" => phase = "TempReadback" /\ ~autoBoot)
      /\ (phase' = "ReadNext" => phase = "WriteNext")
      /\ (phase' = "Rename" => phase = (IF autoBoot THEN "TempReadback" ELSE "ReadNext"))
      /\ (nv.writes' # nv.writes => phase = "WriteNext" /\ ~autoBoot)
      /\ (nv.read' # nv.read => phase = "ReadNext" /\ nv.next = "000A")
      /\ (fbboot' # fbboot /\ fbboot' # "None" =>
            phase = "Rename" /\ phase' = "Reply" /\ fbboot' = tx.temp.kernel
            /\ (autoBoot \/ (nv.next = "000A" /\ nv.read = "000A")))
      /\ (phase' = "Reply" => phase = "Rename" /\ reply' = "Pending" /\ fbboot' = image.kernel)
      /\ (phase = "Reply" => reply' \in {"OKAY", "Lost"} /\ UNCHANGED fbboot)
      /\ (reply' \in {"OKAY", "Lost"} /\ reply' # reply =>
            phase = "Reply" /\ fbboot = image.kernel /\ phase' = "ColdReset")
      /\ (phase = "Select" => nv'.next = "None")
      /\ (phase' = "Q8BStart" => phase = "Select" /\ (autoBoot \/ nv.next = "000A"))
    ]_vars

LoaderOrder ==
  [][ /\ (phase = "Q8BStart" /\ usbFlag => phase' = "USBRescue")
      /\ (phase' = "ReadFile" => phase = "Q8BStart" /\ ~usbFlag /\ fbboot = image.kernel)
      /\ (phase' = "Reopen" => phase = "Delete")
      /\ (phase' = "Decompress" => phase = "CheckAbsent")
      /\ (phase' = "MountVolume" => phase = "Validate")
      /\ (phase' = "DarwinBoot" => phase = "MountVolume")
      /\ (attempts' # attempts => phase = "DarwinBoot" /\ attempts' = attempts + 1)
      /\ (received' # received =>
            phase = "ReadKernel" /\ load'.readChunks = Chunks /\ received' = load.volume.kernel)
      /\ (phase' = "Jump" => phase = "ReadKernel")
      /\ (phase = "Fallback" /\ autoBoot => phase' = "AutoBoot")
      /\ (phase' \in {"Panic", "Running"} => phase = "Jump")
    ]_vars

VerifiedHandoff ==
  /\ (phase \in Consumed =>
        reply \in {"OKAY", "Lost"} /\ load.packed = image.kernel /\ fbboot = "None"
        /\ load.deleted /\ load.reopen = "EFI_NOT_FOUND")
  /\ (phase \in Validated => load.lengthOK /\ load.crcOK /\ load.decoded = image.kernel)
  /\ (phase \in WithVolume =>
        load.volume.kernel = image.kernel /\ load.volume.sidecars = Installed.sidecars)
  /\ (received # "None" => attempts = 1 /\ received = image.kernel)
  /\ (phase \in Executed => received = image.kernel /\ load.readChunks = Chunks)

\* A second, idle USB rescue consumes its flag and returns via firmware.
\* Only AUTO_BOOT.FLAG selects Q8BStart again without another BootNext.
WillRun == fault = "OK" \/ (fault = "USBFlag" /\ autoBoot)

FaultDisposition ==
  /\ (fault \in PreCommit => reply = "None" /\ fbboot = "None")
  /\ (fault \in PreCommit \cup LoadErrors => attempts = 0 /\ received = "None")
  /\ (phase = "USBRescue" => attempts = 0 /\ fbboot = image.kernel /\ ~usbFlag)
  /\ (fault = "USBFlag" /\ ~autoBoot => attempts = 0)
  /\ (fault = "DarwinRead" => received = "None")
  /\ (phase \in Executed => WillRun \/ fault = "Panic")
  /\ (phase \in Normal =>
        /\ (fault \notin PreCommit => reply \in {"OKAY", "Lost"})
        /\ (fault = "DarwinRead" => attempts = 1)
        /\ (WillRun \/ fault \in {"BootReturn", "Panic"} => received = image.kernel))

\* Require positive witnesses as well as safety. Lost ACK and OKAY have the
\* same obligations. A later restart must not repeat a successful handoff.
SuccessRuns == (phase = "FunctionFS" /\ WillRun) ~> (phase = "Running")
PriorityRescue == (phase = "FunctionFS" /\ fault = "USBFlag") ~> (phase = "USBRescue")
RuntimeFaultReached == (phase = "FunctionFS" /\ fault = "Panic") ~> (phase = "Panic")
FailureReturns == (phase = "FunctionFS" /\ ~WillRun) ~> (phase = bootOrder)
RestartReturns == (phase = "Select" /\ attempts > 0) ~> (phase = bootOrder)

=============================================================================
