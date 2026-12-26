------------------------- MODULE UfsPartitionSafety -------------------------
EXTENDS Naturals, FiniteSets

\* Exact Radxa Dragon Q8B (SC8280XP) LUN 0 4096-byte LBA layouts
TotalBlocks      == 31246336
GptStart         == 0
GptEnd           == 15
EarlyLogStart    == 16
EarlyLogEnd      == 255
ShngRootBlocks   == 4297728       \* 17,603,493,888 bytes / 4096
MinGuardBlocks   == 1024          \* 4 MiB isolation guard
ExportBlocks     == 65536         \* 256 MiB export window
BootLogBlocks    == 8192          \* 32 MiB SHLOG001 v5 window
BackupGptStart   == 31246080
BackupGptEnd     == 31246335
UserdataEnd      == 31246079
BootLogEnd       == UserdataEnd
BootLogStart     == BootLogEnd - BootLogBlocks + 1
ExportEnd        == BootLogStart - 1
ExportStart      == ExportEnd - ExportBlocks + 1

\* Layout A: StandaloneEDL (pure macOS, ZERO Ubuntu/Linux on Q8B)
EdlEspStart      == 256
EdlEspEnd        == 131327        \* 512 MiB (131072 * 4096)
EdlUdStart       == 131328
EdlUdBlocks      == UserdataEnd - EdlUdStart + 1
EdlRootEnd       == EdlUdStart + ShngRootBlocks - 1
EdlGuardEnd      == EdlRootEnd + MinGuardBlocks

\* Layout B: DualBootDev (optional developer dual-boot preserving Ubuntu)
DbEspStart       == 256
DbEspEnd         == 65791         \* 256 MiB (65536 * 4096)
DbUbuntuStart    == 65792
DbUbuntuEnd      == 23658751      \* 90 GiB Ubuntu rootfs
DbUdStart        == 23658752
DbUdBlocks       == UserdataEnd - DbUdStart + 1
DbRootEnd        == DbUdStart + ShngRootBlocks - 1
DbGuardEnd       == DbRootEnd + MinGuardBlocks

NoOverlap(a0, a1, b0, b1) == a1 < b0 \/ b1 < a0

\* Exact arithmetic non-overlap proofs for BOTH layouts
ASSUME
  /\ GptStart = 0 /\ GptEnd < EarlyLogStart
  /\ EarlyLogEnd < EdlEspStart
  /\ EdlEspEnd - EdlEspStart + 1 = 131072
  /\ EdlEspEnd < EdlUdStart
  /\ EdlUdBlocks = 31114752
  /\ EdlRootEnd < EdlGuardEnd
  /\ EdlGuardEnd < ExportStart
  /\ ExportEnd < BootLogStart
  /\ BootLogStart = 31237888
  /\ UserdataEnd < BackupGptStart
  /\ BackupGptEnd = TotalBlocks - 1
  /\ EarlyLogEnd < DbEspStart
  /\ DbEspEnd < DbUbuntuStart
  /\ DbUbuntuEnd < DbUdStart
  /\ DbUdBlocks = 7587328
  /\ DbRootEnd < DbGuardEnd
  /\ DbGuardEnd < ExportStart
  /\ NoOverlap(DbUbuntuStart, DbUbuntuEnd, DbUdStart, UserdataEnd)
  /\ NoOverlap(DbUbuntuStart, DbUbuntuEnd, EarlyLogStart, EarlyLogEnd)
  /\ NoOverlap(DbUbuntuStart, DbUbuntuEnd, BootLogStart, BootLogEnd)

Layouts == {"StandaloneEDL", "DualBootDev"}
Regions == {
  "SpiNorXblUefi", "GPT", "EarlyLog", "ESP", "UbuntuRootfs",
  "ShngRoot", "GuardGap", "DataStore", "Export", "BootLog", "BackupGPT"
}

VARIABLES
  layout,
  phase,             \* "Host" | "Runtime"
  backupsPresent,
  loopAttached,
  loopSectorSize,    \* 0 (detached) | 512 | 4096
  writtenRegions,
  earlyLogTouched,
  earlyLogMin,
  earlyLogMax,
  rootWrittenInRuntime

vars == <<layout, phase, backupsPresent, loopAttached, loopSectorSize,
          writtenRegions, earlyLogTouched, earlyLogMin, earlyLogMax,
          rootWrittenInRuntime>>

TypeOK ==
  /\ layout \in Layouts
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
  /\ layout \in Layouts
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
  /\ UNCHANGED <<layout, phase, loopAttached, loopSectorSize, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

\* Standalone EDL flashes LUN 0 only (GPT + ESP + ShngRoot); never touches SPI-NOR/XBL/UEFI
FlashEdlLun0 ==
  /\ layout = "StandaloneEDL"
  /\ phase = "Host"
  /\ ~loopAttached
  /\ writtenRegions' = writtenRegions \cup {"GPT", "ESP", "ShngRoot", "BackupGPT"}
  /\ UNCHANGED <<layout, phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

MountEsp512 ==
  /\ layout = "DualBootDev"
  /\ phase = "Host"
  /\ backupsPresent
  /\ ~loopAttached
  /\ loopAttached' = TRUE
  /\ loopSectorSize' = 512
  /\ UNCHANGED <<layout, phase, backupsPresent, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

WriteEsp ==
  /\ layout = "DualBootDev"
  /\ phase = "Host"
  /\ backupsPresent
  /\ loopAttached
  /\ loopSectorSize = 512
  /\ writtenRegions' = writtenRegions \cup {"ESP"}
  /\ UNCHANGED <<layout, phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

UnmountEsp ==
  /\ loopAttached
  /\ loopAttached' = FALSE
  /\ loopSectorSize' = 0
  /\ UNCHANGED <<layout, phase, backupsPresent, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

FlashUserdataRoot ==
  /\ layout = "DualBootDev"
  /\ phase = "Host"
  /\ backupsPresent
  /\ ~loopAttached
  /\ writtenRegions' = writtenRegions \cup {"ShngRoot"}
  /\ UNCHANGED <<layout, phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

\* UEFI Q8BFastboot whitelist updates (ESP / ShngRoot only; never SPI-NOR/XBL/UEFI/UbuntuRootfs/GPT)
FastbootWriteEsp ==
  /\ phase = "Host"
  /\ (layout = "StandaloneEDL" \/ backupsPresent)
  /\ ~loopAttached
  /\ writtenRegions' = writtenRegions \cup {"ESP"}
  /\ UNCHANGED <<layout, phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

FastbootWriteUserdata ==
  /\ phase = "Host"
  /\ (layout = "StandaloneEDL" \/ backupsPresent)
  /\ ~loopAttached
  /\ writtenRegions' = writtenRegions \cup {"ShngRoot"}
  /\ UNCHANGED <<layout, phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

EnterRuntime ==
  /\ phase = "Host"
  /\ (layout = "StandaloneEDL" \/ backupsPresent)
  /\ ~loopAttached
  /\ phase' = "Runtime"
  /\ UNCHANGED <<layout, backupsPresent, loopAttached, loopSectorSize, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

EarlyLogWrite ==
  /\ phase = "Runtime"
  /\ \E lba \in {EarlyLogStart, 21, EarlyLogEnd} :
       /\ writtenRegions' = writtenRegions \cup {"EarlyLog"}
       /\ earlyLogTouched' = TRUE
       /\ earlyLogMin' = IF ~earlyLogTouched \/ lba < earlyLogMin THEN lba ELSE earlyLogMin
       /\ earlyLogMax' = IF ~earlyLogTouched \/ lba > earlyLogMax THEN lba ELSE earlyLogMax
  /\ UNCHANGED <<layout, phase, backupsPresent, loopAttached, loopSectorSize, rootWrittenInRuntime>>

RuntimeBootLogWrite ==
  /\ phase = "Runtime"
  /\ writtenRegions' = writtenRegions \cup {"BootLog"}
  /\ UNCHANGED <<layout, phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

RuntimeDataWrite ==
  /\ phase = "Runtime"
  /\ writtenRegions' = writtenRegions \cup {"DataStore"}
  /\ UNCHANGED <<layout, phase, backupsPresent, loopAttached, loopSectorSize,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

PowerCycleToHost ==
  /\ phase = "Runtime"
  /\ phase' = "Host"
  /\ UNCHANGED <<layout, backupsPresent, loopAttached, loopSectorSize, writtenRegions,
                 earlyLogTouched, earlyLogMin, earlyLogMax, rootWrittenInRuntime>>

Next ==
  \/ BackupOriginals
  \/ FlashEdlLun0
  \/ MountEsp512
  \/ WriteEsp
  \/ UnmountEsp
  \/ FlashUserdataRoot
  \/ FastbootWriteEsp
  \/ FastbootWriteUserdata
  \/ EnterRuntime
  \/ EarlyLogWrite
  \/ RuntimeBootLogWrite
  \/ RuntimeDataWrite
  \/ PowerCycleToHost

Spec == Init /\ [][Next]_vars

SpiNorBootloaderImmutable == "SpiNorXblUefi" \notin writtenRegions

DualBootUbuntuImmutable ==
  layout = "DualBootDev" => (
    /\ "UbuntuRootfs" \notin writtenRegions
    /\ "GPT" \notin writtenRegions
    /\ "BackupGPT" \notin writtenRegions
  )

EarlyLoggerBounded ==
  earlyLogTouched => (earlyLogMin >= EarlyLogStart /\ earlyLogMax <= EarlyLogEnd)

RootImageImmutableAtRuntime == ~rootWrittenInRuntime

EspMountSectorSize512 == loopAttached => loopSectorSize = 512

LoopDetachedOnPowerCycle == phase = "Runtime" => ~loopAttached

BackupBeforeMutate ==
  (layout = "DualBootDev" /\ (writtenRegions # {} \/ loopAttached)) => backupsPresent

=============================================================================
