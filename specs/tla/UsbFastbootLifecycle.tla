----------------------- MODULE UsbFastbootLifecycle -----------------------
EXTENDS Naturals

\* One optional USB_FASTBOOT.FLAG request, any number of subsequent boots,
\* connections and writes. Independent hotkey/failsafe requests are out of scope.
Layouts == {"DualBootDev", "StandaloneEDL"}
DefaultBoot(l) == IF l = "DualBootDev" THEN "Ubuntu" ELSE "AutoBoot"
NormalBoots == {"Ubuntu", "AutoBoot"}
ReopenResults == {"EFI_NOT_FOUND", "StillPresent", "ReadError"}
BootStages == {"Request", "SetBootNext", "Firmware", "Q8BStart", "ConfirmAbsent",
               "LoadStub", "Linux", "Fallback"} \cup ReopenResults
ResetCauses == {"InitFailed", "TransportFailed", "Timeout", "Reboot"}
Endpoints == {"Waiting", "Online"}
Staging == {"Writing", "Written", "RenameReady"}
FileStages == Staging \cup {"FlashFailed"}
Service == Endpoints \cup FileStages

\* Two distinct payloads let TLC exercise replacement of a previous good update.
Payloads == {"A", "B"}
Chunks == 2
Empty == [id |-> "None", chunks |-> 0]
NoTemp == [dir |-> "None", data |-> Empty]
TargetDir == "EFI/Q8B"

VARIABLES layout, bootOrder, bootNext, flag, entries, phase,
          download, temp, target, idle

boot == <<layout, bootOrder, bootNext, flag, entries>>
files == <<download, temp, target>>
vars == <<boot, phase, files, idle>>

TypeOK ==
  /\ layout \in Layouts
  /\ bootOrder \in NormalBoots
  /\ bootNext \in {"None", "000A"}
  /\ flag \in BOOLEAN
  /\ entries \in 0..2
  /\ phase \in BootStages \cup Service \cup ResetCauses \cup NormalBoots
  /\ download \in {Empty} \cup [id : Payloads, chunks : 0..Chunks]
  /\ temp \in {NoTemp} \cup [dir : {TargetDir}, data : [id : Payloads, chunks : 0..Chunks]]
  /\ target \in [id : Payloads \cup {"Original"}, chunks : 0..Chunks]
  /\ idle \in BOOLEAN

Init ==
  /\ layout \in Layouts
  /\ bootOrder = DefaultBoot(layout)
  /\ bootNext = "None"
  /\ flag = FALSE
  /\ entries = 0
  /\ phase \in {"Request", "Firmware"}
  /\ download = Empty
  /\ temp = NoTemp
  /\ target = [id |-> "Original", chunks |-> Chunks]
  /\ idle = FALSE

\* The only writer of EFI/Q8B/USB_FASTBOOT.FLAG. No implicit re-arm on reboot.
StageFlag ==
  /\ phase = "Request"
  /\ flag' = TRUE
  /\ phase' = IF layout = "DualBootDev" THEN "SetBootNext" ELSE "Firmware"
  /\ UNCHANGED <<bootNext, entries>>

\* A failed BootNext write can strand the flag without changing BootOrder.
SetBootNext ==
  /\ phase = "SetBootNext"
  /\ UNCHANGED <<flag, entries>>
  /\ \/ /\ bootNext' = "000A"
        /\ phase' = "Firmware"
     \/ /\ bootNext' = "None"
        /\ phase' = "Fallback"

SelectBoot ==
  /\ phase = "Firmware"
  /\ phase' = IF bootNext = "000A" \/ layout = "StandaloneEDL"
              THEN "Q8BStart" ELSE bootOrder
  /\ bootNext' = "None"
  /\ UNCHANGED <<flag, entries>>

\* Q8BStart.efi: a successful delete call can still leave the flag present.
InspectAndDelete ==
  /\ phase = "Q8BStart"
  /\ UNCHANGED <<bootNext, entries>>
  /\ \/ /\ ~flag
        /\ phase' = bootOrder
        /\ UNCHANGED flag
     \/ /\ flag
        /\ phase' = "Fallback"       \* open/delete failed
        /\ UNCHANGED flag
     \/ /\ flag
        /\ phase' = "ConfirmAbsent"
        /\ flag' \in BOOLEAN

\* An I/O error is possible even when deletion did remove the file.
ReopenFlag ==
  /\ phase = "ConfirmAbsent"
  /\ phase' \in {"ReadError", IF flag THEN "StillPresent" ELSE "EFI_NOT_FOUND"}
  /\ UNCHANGED <<flag, bootNext, entries>>

CheckResult ==
  /\ phase \in ReopenResults
  /\ phase' = IF phase = "EFI_NOT_FOUND" THEN "LoadStub" ELSE "Fallback"
  /\ UNCHANGED <<flag, bootNext, entries>>

LaunchStub ==
  /\ phase = "LoadStub"
  /\ entries' = entries + 1          \* count attempts, including LoadImage/StartImage failure
  /\ phase' \in {"Linux", "Fallback"}
  /\ UNCHANGED <<flag, bootNext>>

BootStep ==
  /\ UNCHANGED <<layout, bootOrder, files, idle>>
  /\ \/ StageFlag
     \/ SetBootNext
     \/ SelectBoot
     \/ InspectAndDelete
     \/ ReopenFlag
     \/ CheckResult
     \/ LaunchStub
     \/ /\ phase = "Linux"           \* independent EFI stub + initramfs, FunctionFS bind
        /\ phase' \in {"Waiting", "InitFailed"}
        /\ UNCHANGED <<flag, bootNext, entries>>
     \/ /\ phase = "Fallback"        \* assume normal boot selection resumes on return to BDS
        /\ phase' = bootOrder
        /\ UNCHANGED <<flag, bootNext, entries>>

\* Reuse the same firmware selection on reset and later ordinary boots.
Restart ==
  /\ phase \in ResetCauses \cup NormalBoots
  /\ phase' = "Firmware"
  /\ UNCHANGED <<boot, files, idle>>

\* fb_proto.c: download replaces the buffer, feed_data makes it ready at full size.
Receiving == download # Empty /\ download.chunks < Chunks

HostPacket ==
  /\ phase = "Online"
  /\ idle' = FALSE
  /\ UNCHANGED <<boot, target>>
  /\ \/ /\ Receiving
        /\ download' = [download EXCEPT !.chunks = @ + 1]
        /\ UNCHANGED <<phase, temp>>
     \/ /\ ~Receiving
        /\ download' \in [id : Payloads, chunks : {0}]
        /\ UNCHANGED <<phase, temp>>
     \/ /\ ~Receiving                \* getvar or a rejected command
        /\ UNCHANGED <<phase, download, temp>>
     \/ /\ download.chunks = Chunks  \* flash starts with a private prefix
        /\ phase' = "Writing"
        /\ temp' = [dir |-> TargetDir, data |-> [download EXCEPT !.chunks = 1]]
        /\ UNCHANGED download

Connect ==
  /\ phase = "Waiting"
  /\ phase' = "Online"
  /\ idle' = FALSE
  /\ UNCHANGED <<boot, files>>

\* FunctionFS disable/unbind or endpoint loss: fb_proto_release_download
\* clears even a completed buffer before another host can issue commands.
Disconnect ==
  /\ phase \in {"Online"} \cup FileStages
  /\ phase' = "Waiting"
  /\ download' = Empty
  /\ temp' = NoTemp
  /\ idle' = FALSE
  /\ UNCHANGED <<boot, target>>

HostActivity == Connect \/ Disconnect \/ HostPacket

\* One synchronous ESP file operation. A disconnect before rename abandons
\* staging. After rename the published file survives even if the ACK is lost.
FileStep ==
  /\ UNCHANGED <<boot, download, idle>>
  /\ \/ /\ phase = "Writing"
        /\ phase' = "Written"
        /\ temp' = [temp EXCEPT !.data = download]
        /\ UNCHANGED target
     \/ /\ phase = "Written"
        /\ phase' = "RenameReady"    \* fsync and close succeeded
        /\ UNCHANGED <<temp, target>>
     \/ /\ phase = "RenameReady"
        /\ phase' = "Online"
        /\ target' = temp.data       \* same-directory rename
        /\ temp' = NoTemp
     \/ /\ phase \in Staging
        /\ phase' = "FlashFailed"    \* short write, flush or rename failure
        /\ temp' = NoTemp
        /\ UNCHANGED target
     \/ /\ phase = "FlashFailed"
        /\ phase' = "Online"
        /\ UNCHANGED <<temp, target>>

ExitService(reason) ==
  /\ phase' = reason
  /\ download' = Empty
  /\ temp' = NoTemp
  /\ idle' = FALSE
  /\ UNCHANGED <<boot, target>>

Reboot ==
  /\ phase = "Online"
  /\ ~Receiving                      \* command boundary in fb_proto.c
  /\ ExitService("Reboot")

\* Two ticks without USB activity stand for an idle timeout, including no host.
TimerStep ==
  /\ phase \in Endpoints
  /\ IF idle THEN ExitService("Timeout")
     ELSE /\ idle' = TRUE
          /\ UNCHANGED <<boot, phase, files>>

Next ==
  \/ BootStep
  \/ Restart
  \/ HostActivity
  \/ FileStep
  \/ Reboot
  \/ TimerStep
  \/ (phase \in Endpoints /\ ExitService("TransportFailed"))

Spec ==
  /\ Init /\ [][Next]_vars
  /\ WF_vars(BootStep)                 \* firmware and init return success or failure
  /\ WF_vars(FileStep)                 \* outstanding local I/O eventually returns
  /\ WF_vars(TimerStep)                \* the idle clock runs while servicing endpoints
  /\ WF_vars(phase \in ResetCauses /\ Restart)  \* requested resets reach firmware

BootSelection ==
  /\ bootOrder = DefaultBoot(layout)
  /\ (phase \in NormalBoots => phase = bootOrder)
  /\ (bootNext = "000A" => layout = "DualBootDev" /\ phase = "Firmware" /\ flag)

OneShot ==
  /\ entries <= 1
  /\ (entries > 0 => ~flag /\ bootNext = "None")
  /\ (phase \in {"Linux"} \cup Service \cup ResetCauses => entries = 1)

EntryOrder ==
  [][ /\ (phase = "SetBootNext" /\ phase' = "Firmware" => bootNext' = "000A")
      /\ (phase' = "Q8BStart" /\ layout = "DualBootDev" => bootNext = "000A")
      /\ (bootNext = "000A" => phase' = "Q8BStart" /\ bootNext' = "None")
      /\ (phase' = "ConfirmAbsent" => phase = "Q8BStart" /\ flag)
      /\ (phase' \in ReopenResults => phase = "ConfirmAbsent")
      /\ (phase' = "LoadStub" => phase = "EFI_NOT_FOUND" /\ ~flag)
      /\ (phase' = "Linux" => phase = "LoadStub")
      /\ (~flag /\ phase # "Request" => ~flag')
    ]_vars

NoStaleDownload ==
  /\ (phase \notin ({"Online"} \cup FileStages) => download = Empty)
  /\ (phase \in FileStages => download.chunks = Chunks)

CompleteFilesOnly ==
  /\ target.chunks = Chunks
  /\ IF phase \in Staging
     THEN /\ temp.dir = TargetDir
          /\ temp.data.id = download.id
          /\ (phase # "Writing" => temp.data = download)
     ELSE temp = NoTemp

OnlyRenamePublishes ==
  [][target' # target => (phase = "RenameReady" /\ phase' = "Online"
                         /\ temp.dir = TargetDir /\ target' = temp.data)]_vars

BootResolves == (phase \in BootStages) ~> (phase \in NormalBoots \cup Service)
ExitReturnsToDefault == (phase \in ResetCauses \cup {"Fallback"}) ~> (phase = bootOrder)
DownloadResolves == Receiving ~> ~Receiving
FlashResolves == (phase \in FileStages) ~> (phase \in Endpoints)
SilentHostRecovery == (<>[][~HostActivity]_vars) => ((phase \in Service) ~> (phase = bootOrder))

=============================================================================
