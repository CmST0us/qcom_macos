------------------------- MODULE UfsPartitionSafety -------------------------
EXTENDS Naturals, FiniteSets

\* Exact Radxa Dragon Q8B (SC8280XP) LUN 0 4096-byte LBA layout
TotalBlocks     == 31246336
GptStart        == 0
GptEnd          == 15
EarlyLogStart   == 16
EarlyLogEnd     == 255
EspStart        == 256
EspEnd          == 65791
UbuntuStart     == 65792
UbuntuEnd       == 23658751
UserdataStart   == 23658752
UserdataEnd     == 31246079
ShngRootBlocks  == 4297728       \* 17,603,493,888 bytes / 4096
ShngRootStart   == UserdataStart
ShngRootEnd     == ShngRootStart + ShngRootBlocks - 1
MinGuardBlocks  == 1024          \* 4 MiB isolation guard
GuardStart      == ShngRootEnd + 1
GuardEnd        == GuardStart + MinGuardBlocks - 1
BootLogBlocks   == 8192          \* 32 MiB SHLOG001 v5 window
ExportBlocks    == 65536         \* 256 MiB export window below BootLog
BootLogEnd      == UserdataEnd
BootLogStart    == BootLogEnd - BootLogBlocks + 1
ExportEnd       == BootLogStart - 1
ExportStart     == ExportEnd - ExportBlocks + 1
DataStoreStart  == GuardEnd + 1
DataStoreEnd    == ExportStart - 1
BackupGptStart  == 31246080
BackupGptEnd    == 31246335

Regions == {
  "GPT", "EarlyLog", "ESP", "UbuntuRootfs",
  "ShngRoot", "GuardGap", "DataStore", "Export", "BootLog", "BackupGPT"
}

NoOverlap(a0, a1, b0, b1) == a1 < b0 \/ b1 < a0

\* Exact arithmetic non-overlap proof for LUN 0
ASSUME
  /\ GptStart = 0 /\ GptEnd < EarlyLogStart
  /\ EarlyLogEnd < EspStart
  /\ EspEnd < UbuntuStart
  /\ UbuntuEnd < ShngRootStart
  /\ ShngRootEnd < GuardStart
  /\ GuardEnd - GuardStart + 1 = MinGuardBlocks
  /\ GuardEnd < DataStoreStart
  /\ DataStoreStart <= DataStoreEnd
  /\ DataStoreEnd < ExportStart
  /\ ExportEnd < BootLogStart
  /\ BootLogEnd = UserdataEnd
  /\ UserdataEnd - UserdataStart + 1 = 7587328
  /\ BootLogStart = 31237888
  /\ UserdataEnd < BackupGptStart
  /\ BackupGptEnd = TotalBlocks - 1
  /\ NoOverlap(UbuntuStart, UbuntuEnd, ShngRootStart, ShngRootEnd)
  /\ NoOverlap(UbuntuStart, UbuntuEnd, EarlyLogStart, EarlyLogEnd)
  /\ NoOverlap(UbuntuStart, UbuntuEnd, BootLogStart, BootLogEnd)

VARIABLES
  phase,             \* "Host" | "Runtime"
  backupsPresent,    \* ESP and GPT backups saved before any mutation
  loopAttached,      \* host loop device attached to /dev/sda1
  loopSectorSize,    \* 0 (detached) | 512 | 4096
  writtenRegions,    \* subset of Regions ever written in this model trace
  earlyLogTouched,   \* BOOLEAN
  earlyLogMin,       \* 0 (none) or lowest written LBA
  earlyLogMax,       \* 0 (none) or highest written LBA
  rootWrittenInRuntime

vars == <<phase, backupsPresent, loopAttached, loopSectorSize,
          writtenRegions, earlyLogTouched, earlyLogMin, earlyLogMax,
          rootWrittenInRuntime>>

TypeOK ==
  /\ phase \in {"Host", "Runtime"}
  /\ backupsPresent \in BOOLEAN
  /\ loopAttached \in BOOLEAN
  /\ loopSectorSize \in {0, 512, 4096}
  /\ writtenRegions \subseteq Regions
  /\ earlyLogTouched \in BOOLEAN
  /\ earlyLogMin \in {0, EarlyLogStart, 21, EarlyLogEnd}
  /\ earlyLogMax \in {0, EarlyLogStart, 21, EarlyLogEnd}
  /\ rootWrittenInRuntime \in BOOLEAN

Init ==
  /\ phase = "Host"
  /\ backupsPresent = FALSE
  /\ loopAttached = FALSE
  /\ loopSectorSize = 0
  /\ writtenRegions = {}
  /\ earlyLogTouched = FALSE
  /\ earlyLogMin = 0
  /\ earlyLogMax = 0
  /\ rootWrittenInRuntime = FALSE

BackupOriginals ==
  /\ phase = "Host"
  /\ ~backupsPresent
  /\ backupsPresent' = TRUE
  /\ UNCHANGED <<phase, loopAttached, loopSectorSize, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

MountEsp512 ==
  /\ phase = "Host"
  /\ backupsPresent
  /\ ~loopAttached
  /\ loopAttached' = TRUE
  /\ loopSectorSize' = 512
  /\ UNCHANGED <<phase, backupsPresent, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

WriteEsp ==
  /\ phase = "Host"
  /\ backupsPresent
  /\ loopAttached
  /\ loopSectorSize = 512
  /\ writtenRegions' = writtenRegions \cup {"ESP"}
  /\ UNCHANGED <<phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

UnmountEsp ==
  /\ phase = "Host"
  /\ loopAttached
  /\ loopAttached' = FALSE
  /\ loopSectorSize' = 0
  /\ UNCHANGED <<phase, backupsPresent, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

FlashUserdataRoot ==
  /\ phase = "Host"
  /\ backupsPresent
  /\ ~loopAttached
  /\ writtenRegions' = writtenRegions \cup {"ShngRoot"}
  /\ UNCHANGED <<phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

EnterRuntime ==
  /\ phase = "Host"
  /\ backupsPresent
  /\ ~loopAttached
  /\ phase' = "Runtime"
  /\ UNCHANGED <<backupsPresent, loopAttached, loopSectorSize, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

EarlyLogWrite ==
  /\ phase = "Runtime"
  /\ \E lba \in {EarlyLogStart, 21, EarlyLogEnd} :
       /\ writtenRegions' = writtenRegions \cup {"EarlyLog"}
       /\ earlyLogTouched' = TRUE
       /\ earlyLogMin' = IF ~earlyLogTouched \/ lba < earlyLogMin THEN lba ELSE earlyLogMin
       /\ earlyLogMax' = IF ~earlyLogTouched \/ lba > earlyLogMax THEN lba ELSE earlyLogMax
  /\ UNCHANGED <<phase, backupsPresent, loopAttached, loopSectorSize, rootWrittenInRuntime>>

RuntimeBootLogWrite ==
  /\ phase = "Runtime"
  /\ writtenRegions' = writtenRegions \cup {"BootLog"}
  /\ UNCHANGED <<phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

RuntimeDataWrite ==
  /\ phase = "Runtime"
  /\ writtenRegions' = writtenRegions \cup {"DataStore"}
  /\ UNCHANGED <<phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

PowerCycleToHost ==
  /\ phase = "Runtime"
  /\ phase' = "Host"
  /\ UNCHANGED <<backupsPresent, loopAttached, loopSectorSize, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

Next ==
  \/ BackupOriginals
  \/ MountEsp512
  \/ WriteEsp
  \/ UnmountEsp
  \/ FlashUserdataRoot
  \/ EnterRuntime
  \/ EarlyLogWrite
  \/ RuntimeBootLogWrite
  \/ RuntimeDataWrite
  \/ PowerCycleToHost

Spec == Init /\ [][Next]_vars

NoOverlapRegions ==
  /\ GptEnd < EarlyLogStart
  /\ EarlyLogEnd < EspStart
  /\ EspEnd < UbuntuStart
  /\ UbuntuEnd < ShngRootStart
  /\ ShngRootEnd < GuardStart
  /\ GuardEnd < DataStoreStart
  /\ DataStoreEnd < ExportStart
  /\ ExportEnd < BootLogStart
  /\ BootLogEnd = UserdataEnd
  /\ UserdataEnd < BackupGptStart

UbuntuRootfsImmutable ==
  /\ "UbuntuRootfs" \notin writtenRegions
  /\ "GPT" \notin writtenRegions
  /\ "BackupGPT" \notin writtenRegions

EarlyLoggerBounded ==
  earlyLogTouched => (earlyLogMin >= EarlyLogStart /\ earlyLogMax <= EarlyLogEnd)

RootImageImmutableAtRuntime == ~rootWrittenInRuntime

EspMountSectorSize512 == loopAttached => loopSectorSize = 512

LoopDetachedOnPowerCycle == phase = "Runtime" => ~loopAttached

BackupBeforeMutate == (writtenRegions # {} \/ loopAttached) => backupsPresent

=============================================================================
