------------------------------ MODULE DualPortEthernet ------------------------------
EXTENDS Naturals

\* 一轮 q8b-lan=1，单个 MMIO worker，两个端口共用一个 TC9563 桥。
\* 集合对应驱动位掩码。一次运行同时计算 verify(port=0/1) 的结果。
\* 依据（相对项目根）为 board/package/RadxaQ8BLan{,Pcie,Mac}.cpp 和
\* scripts/lib/tc9563_lan_verify.py。启动身份、同轮助手及日志格式由回放入口校验。
Ports == {0, 1}
Starting == {"PF1", "PF0"}
Observations == {"Carrier", "Bound", "Unbound", "Error", "Gap", "Unplug", "Fault"}
NoEvent == [port |-> 0, kind |-> "None", tx |-> {}, rx |-> {}]

VARIABLES phase, bridge, held, checked, ready, masters,
          carrier, failed, streak, event, normal, idle, masterOff, stopOK, passed
dma == <<held, checked, ready>>
network == <<carrier, failed, streak>>
shutdown == <<normal, idle, masterOff, stopOK, passed>>
vars == <<phase, bridge, dma, masters, network, event, shutdown>>

Init ==
    /\ phase = "Bridge" /\ bridge = "Cold"
    /\ held = {} /\ checked = {} /\ ready = {} /\ masters = {}
    /\ carrier = {} /\ failed = {} /\ streak = [p \in Ports |-> 0] /\ event = NoEvent
    /\ normal = FALSE /\ idle = {} /\ masterOff = FALSE /\ stopOK = FALSE /\ passed = {}

\* prepare() 确认两 PF 的 BAR、共享映射及 PF0 的 AXI 翻译，BME 仍关闭。
Prepare ==
    /\ phase = "Bridge"
    /\ bridge' \in {"Cold", "Up"}
    /\ phase' = IF bridge' = "Up" THEN "PF1" ELSE "Done"
    /\ UNCHANGED <<dma, masters, network, event, shutdown>>

\* PF1 先尝试。held 是 prepare 成功的内存，checked 是通过连续长度、
\* 36 位范围、16 KiB 对齐和逐页 PA 校验的内存。复位并建环后才置 ready。
Current == IF phase = "PF1" THEN 1 ELSE 0
Following == IF phase = "PF1" THEN "PF0" ELSE "Enable"
StartPort ==
    /\ phase \in Starting
    /\ LET p == Current IN
       \/ /\ p \notin held /\ held' = held \cup {p}
          /\ UNCHANGED <<phase, checked, ready>>
       \/ /\ p \in held \ checked /\ checked' = checked \cup {p}
          /\ UNCHANGED <<phase, held, ready>>
       \/ /\ p \in checked /\ ready' = ready \cup {p} /\ phase' = Following
          /\ UNCHANGED <<held, checked>>
       \/ /\ phase' = Following /\ held' = held \ {p} /\ checked' = checked \ {p}
          /\ UNCHANGED ready
    /\ UNCHANGED <<bridge, masters, network, event, shutdown>>

\* master(ready) 复核映射再开启桥和各 PF。masters 是可能仍有 BME 的
\* PF 上界。部分写入、回读失败及回滚后的任意残留都必须进入 shutdownPorts。
Enable ==
    /\ phase = "Enable" /\ ready # {}
    /\ \/ /\ phase' = "Poll" /\ masters' = ready
       \/ /\ phase' = "Drain" /\ masters' \in SUBSET ready
    /\ UNCHANGED <<bridge, dma, network, event, shutdown>>

\* Carrier 合并发布、PHY 有载波、BSD 启用与 MAC 启动。Bound 代表同一助手在该口
\* 绑定 IPv4/DHCP、DNS、HTTP 200 和内容均通过。独立枚举本次可用的
\* 物理 TX、RX 增量端口集合，缺样或复用区间视为没有对应增量。
\* Unbound 代表绑定失败，Error 含等待、路径变更或其余失败，Gap 表示
\* 采样或时效中断。只清连续成功数，累计 errors 的一致性由 _probes 校验。
Observe(p, kind) ==
    /\ phase = "Poll" /\ p \in ready \ failed
    /\ IF p \in carrier THEN kind # "Carrier" ELSE kind \in {"Carrier", "Fault"}
    /\ \E tx, rx \in IF kind \in {"Bound", "Unbound"} THEN SUBSET carrier ELSE {{}} :
        /\ event' = [port |-> p, kind |-> kind, tx |-> tx, rx |-> rx]
        /\ LET online == kind = "Bound" /\ p \in tx \cap rx
           IN streak' = [streak EXCEPT ![p] = IF ~online THEN 0 ELSE IF @ = 2 THEN 2 ELSE @ + 1]
    /\ carrier' = IF kind \in {"Fault", "Unplug"} THEN carrier \ {p} ELSE carrier \cup {p}
    /\ failed' = IF kind = "Fault" THEN failed \cup {p} ELSE failed
    /\ UNCHANGED <<phase, bridge, dma, masters, shutdown>>

\* running() 在每个 start() 之间检查。正常离开 pollPorts 才能签发
\* stop=1。停机时冻结助手和 MAC 的最后一段证据。
RequestStop ==
    /\ phase \in Starting \cup {"Enable", "Poll"} /\ held = ready
    /\ phase' = "Drain" /\ normal' = (phase = "Poll") /\ event' = NoEvent
    /\ UNCHANGED <<bridge, dma, masters, network, idle, masterOff, stopOK, passed>>

\* PCIe 掉线与单口拔线不同。若轮询退出后链路已恢复，可尝试安全回收，
\* 但 worker 已记下 link-lost。持续断链时不能确认总线主控已关闭。
LosePCIe ==
    /\ bridge = "Up" /\ phase \in Starting \cup {"Enable", "Poll", "Drain", "Close"}
    /\ bridge' \in IF phase = "Poll" THEN {"Lost", "Up"} ELSE {"Lost"}
    /\ phase' = IF phase = "Close" THEN "Close" ELSE "Drain"
    /\ held' = ready /\ checked' = ready /\ event' = NoEvent
    /\ UNCHANGED <<ready, masters, network, shutdown>>

\* 端口故障时立即请求停机。收尾时每个 ready 口最多再调用两次 mac.stop()。
\* 仅确认停机及复位成功才算 idle。
\* 枚举最终应答掩码，包括前一口成功、后一口失败。关桥回读单独建模。
Drain ==
    /\ phase = "Drain" /\ phase' = "Close"
    /\ idle' \in IF bridge = "Up" THEN SUBSET ready ELSE {{}}
    /\ UNCHANGED <<bridge, dma, masters, network, event, normal, masterOff, stopOK, passed>>

\* masterOff 表示两个 PF 的 BME 均已清零、在途事务已排空且各级桥已关闭。
\* 任一回读失败或超时都保留原先可能发起 DMA 的端口集合及全部内存。
CloseMaster ==
    /\ phase = "Close" /\ phase' = "Retire"
    /\ masterOff' \in IF bridge = "Up" THEN BOOLEAN ELSE {FALSE}
    /\ masters' = IF masterOff' THEN {} ELSE masters
    /\ UNCHANGED <<bridge, dma, network, event, normal, idle, stopOK, passed>>

Retire ==
    /\ phase = "Retire" /\ phase' = "Done"
    /\ held' = IF masterOff /\ idle = ready THEN {} ELSE held
    /\ stopOK' = (normal /\ ready # {} /\ idle = ready /\ masterOff)
    /\ passed' = IF stopOK' THEN {p \in ready : streak[p] = 2} ELSE {}
    /\ UNCHANGED <<bridge, checked, ready, masters, network, event, normal, idle, masterOff>>

\* 截至调用方等待超时的快照。worker 尚未完成，不能推断释放或签发回执。
Timeout ==
    /\ phase \in {"Drain", "Close"} /\ phase' = "Timeout"
    /\ UNCHANGED <<bridge, dma, masters, network, event, shutdown>>

Advance == Prepare \/ StartPort \/ Enable \/ RequestStop \/ LosePCIe
           \/ Drain \/ CloseMaster \/ Retire \/ Timeout
Terminal == phase \in {"Done", "Timeout"}
Next ==
    \/ Advance
    \/ \E p \in Ports, kind \in Observations : Observe(p, kind)
    \/ Terminal /\ UNCHANGED vars

\* 试验有结束请求。弱公平排除无限轮询，不假设设备应答或网络成功。
Spec == Init /\ [][Next]_vars /\ WF_vars(Advance)

TypeOK ==
    /\ phase \in Starting \cup {"Bridge", "Enable", "Poll", "Drain", "Close", "Retire", "Done", "Timeout"}
    /\ bridge \in {"Cold", "Up", "Lost"}
    /\ held \subseteq Ports /\ checked \subseteq Ports /\ ready \subseteq Ports
    /\ masters \subseteq Ports /\ carrier \subseteq Ports /\ failed \subseteq Ports
    /\ streak \in [Ports -> 0..2]
    /\ event \in [port: Ports, kind: Observations \cup {"None"}, tx: SUBSET Ports, rx: SUBSET Ports]
    /\ normal \in BOOLEAN /\ idle \subseteq Ports /\ masterOff \in BOOLEAN
    /\ stopOK \in BOOLEAN /\ passed \subseteq Ports

DMAOwnership ==
    /\ ready \subseteq checked /\ masters \subseteq ready /\ masters \subseteq held
    /\ (phase \in Starting => bridge = "Up" /\ masters = {} /\ Current \notin ready
                               /\ checked \subseteq held /\ held \ ready \subseteq {Current})
    /\ (phase = "PF1" => 0 \notin held)
    /\ (phase = "Enable" => bridge = "Up" /\ masters = {} /\ held = ready)
    /\ (phase = "Poll" => bridge = "Up" /\ ready # {} /\ masters = ready /\ held = ready)
    /\ (bridge = "Cold" => held = {} /\ ready = {} /\ ~masterOff)
    /\ (masterOff => bridge = "Up" /\ masters = {})

Retention ==
    /\ idle \subseteq ready
    /\ (phase \in {"Drain", "Close", "Retire", "Timeout"} => held = ready)
    /\ (bridge = "Lost" => held = ready /\ ~masterOff /\ ~stopOK)
    /\ (phase = "Done" => held = IF idle = ready /\ masterOff THEN {} ELSE ready)
    /\ (stopOK <=> phase = "Done" /\ normal /\ ready # {} /\ ready = idle /\ masterOff)

Acceptance ==
    /\ carrier \subseteq ready \ failed /\ failed \subseteq ready
    /\ \A p \in Ports :
        /\ (streak[p] > 0 => p \in carrier)
        /\ (p \in passed <=> stopOK /\ p \in idle /\ held = {} /\ streak[p] = 2)

DMAOrder ==
    [][ /\ (checked' \ checked # {} => phase \in Starting /\ checked' \ checked = {Current}
                                      /\ Current \in held)
        /\ ready \subseteq ready'
        /\ (ready' \ ready # {} => phase \in Starting /\ ready' \ ready = {Current}
                                  /\ Current \in checked /\ Current \in held)
        /\ (masters' \ masters # {} => phase = "Enable" /\ bridge = "Up"
                                      /\ masters' \subseteq checked /\ masters' \subseteq held)
        /\ (masters \ masters' # {} => phase = "Close" /\ masterOff')
        /\ (idle' \ idle # {} => phase = "Drain" /\ bridge = "Up")
        /\ (~masterOff /\ masterOff' => phase = "Close")
        /\ ((held \ held') \cap ready # {} => phase = "Retire" /\ idle = ready /\ masterOff)
        /\ (~normal /\ normal' => phase = "Poll" /\ phase' = "Drain")
      ]_vars

\* 同口才能延长连续成功。另一口的成功、失败和拔线均不能改动本口。
EvidenceOrder ==
    [][ IF phase = "Poll" /\ phase' = "Poll"
        THEN LET p == event'.port IN
             /\ p \in masters \ failed
             /\ streak'[1-p] = streak[1-p]
             /\ IF event'.kind = "Bound" /\ p \in event'.tx /\ p \in event'.rx
                THEN p \in carrier /\ streak'[p] = (IF streak[p] = 0 THEN 1 ELSE 2)
                ELSE streak'[p] = 0
        ELSE UNCHANGED network
      ]_vars

\* 避免删去单口失败、双口成功、丢链或部分排空分支后仍空泛通过。
Coverage ==
    /\ (phase = "Bridge" =>
          /\ ENABLED (Next /\ phase' = "PF1") /\ ENABLED (Next /\ phase' = "Done"))
    /\ (phase \in Starting =>
          /\ ENABLED (Next /\ phase' = Following /\ ready' = ready)
          /\ CASE Current \notin held -> ENABLED (Next /\ Current \in held')
               [] Current \notin checked -> ENABLED (Next /\ Current \in checked')
               [] OTHER -> ENABLED (Next /\ phase' = Following /\ Current \in ready'))
    /\ (phase = "Enable" /\ ready # {} =>
          /\ ENABLED (Next /\ phase' = "Poll")
          /\ \A m \in SUBSET ready : ENABLED (Next /\ phase' = "Drain" /\ masters' = m))
    /\ (phase = "Poll" =>
          /\ ENABLED (Next /\ normal') /\ ENABLED (Next /\ bridge' = "Lost")
          /\ ENABLED (Next /\ phase' = "Drain" /\ bridge' = "Up" /\ ~normal')
          /\ \A p \in ready \ failed :
              IF p \in carrier
              THEN /\ ENABLED (Next /\ event'.port = p /\ event'.kind = "Bound" /\ p \in event'.tx \cap event'.rx)
                   /\ ENABLED (Next /\ event'.port = p /\ event'.kind = "Error")
              ELSE ENABLED (Next /\ event'.port = p /\ event'.kind = "Carrier"))
    /\ (phase = "Drain" /\ bridge = "Up" =>
          \A a \in SUBSET ready : ENABLED (Next /\ phase' = "Close" /\ idle' = a))
    /\ (phase = "Close" /\ bridge = "Up" =>
          /\ \A off \in BOOLEAN : ENABLED (Next /\ phase' = "Retire" /\ masterOff' = off)
          /\ ENABLED (Next /\ bridge' = "Lost") /\ ENABLED (Next /\ phase' = "Timeout"))

Resolves == <>Terminal
=============================================================================
