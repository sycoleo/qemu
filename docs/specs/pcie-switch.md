# PCIe Switch 硬件模块与寄存器布局说明

本文档描述 `pcie-switch`（Switch 顶层设备）、`pcie-switch-lut`（Lookup Table）与 `pcie-switch-station`（Station / Port）在 Switch 内部管理总线（`pcie-switch-bus`）上的 MMIO 寄存器布局及访问语义。

相关头文件与实现：
- `include/hw/pci-bridge/pcie_switch.h`
- `hw/pci-bridge/pcie_switch.c`
- `hw/pci-bridge/pcie_switch_lut.c`
- `hw/pci-bridge/pcie_switch_station.c`

## 1. 硬件约束与地址空间总览

- Station 数量 `n`：`1 <= n <= 20`（由 JSON 配置文件或 `num-stations` 属性指定）
- 每 Station Port 数量：固定 `4` 个（最大 80 个 Port，全局索引 `port_idx = station * 4 + port`）
- `pcie-switch` 为 `SysBusDevice`，暴露总大小 **1 MiB (`0x100000`)** 的小端 MMIO 窗口（SoC 板级代码通过 `sysbus_mmio_map()` 映射，CLI/测试可通过 `mmio-base=<addr>` 映射）

| 偏移范围 | 大小 | 挂载设备 | 说明 |
| :--- | :--- | :--- | :--- |
| `0x00000` ~ `0x0FFFF` | 64 KiB | `pcie-switch-lut` | Lookup Table 全局信息与每 Port 路由/窗口表项 |
| `0x10000` ~ `0x5FFFF` | `n * 16 KiB`（最大 320 KiB） | `pcie-switch-station[0..n-1]` | Station `s` 位于 `0x10000 + s * 0x4000`；其中 Port `p` (`0..3`) 占 4 KiB PCIe Config Space |
| `0x60000` ~ `0xFFFFF` | 640 KiB | Reserved | 保留扩展空间 |

---

## 2. Lookup Table (`pcie-switch-lut`) 寄存器布局

访问宽度：32-bit（4 字节对齐，小端）。

### 2.1 全局头寄存器（偏移 `0x0000` ~ `0x00FF`）

| 偏移 | 名称 | 权限 | 默认值 / 说明 |
| :--- | :--- | :--- | :--- |
| `0x0000` | `MAGIC` | RO | `0x5053574C` (`"PSWL"`) |
| `0x0004` | `VERSION` | RO | `0x00010000` (v1.0) |
| `0x0008` | `NUM_STATIONS` | RO | 当前配置的 Station 数量 `n` (`1..20`) |
| `0x000C` | `PORTS_PER_STATION` | RO | 固定 `4` |
| `0x0010` | `TOTAL_PORTS` | RO | 总 Port 数 `n * 4` (`4..80`) |
| `0x0020` | `CLR_PORT` | WO | 按 Port 清除 LUT 表项（读返回 `0`，`PORT_IDX >= TOTAL_PORTS` 时忽略）：<br>`[7:0]` `PORT_IDX` (`station * 4 + port`)<br>`[8]` `CLR_CTRL` (`0`=仅清 `BUS_NUM` 与全部 base/limit 窗口；`1`=连同 `PORT_CTRL` 清零，并将对应 Port 类型同步恢复为 `DSP`) |
| `0x0024` | `CLR_DOMAIN` | WO | 按 Domain 清除 LUT 表项（读返回 `0`）：<br>`[7:0]` `DOMAIN_ID` (`0..255`)<br>`[8]` `CLR_CTRL` (`0`=仅清 `BUS_NUM` 与全部 base/limit 窗口；`1`=连同 `PORT_CTRL` 清零并同步恢复为 `DSP`)<br>`[9]` `DSP_ONLY` (`0`=清除同 domain 全部端口，`1`=仅清除同 domain 的 DSP) |
| `0x0028` | `CLR_ALL` | WO | 清除全部 LUT 表项（读返回 `0`）：<br>`[0]` `TRIGGER` (写 `1` 触发，写 `0` 无操作)<br>`[8]` `CLR_CTRL` (`0`=仅清 `BUS_NUM` 与全部 base/limit 窗口；`1`=连同 `PORT_CTRL` 清零并同步恢复为 `DSP`) |

### 2.2 每 Port 表项寄存器

表项基址公式（`port_idx = station * 4 + port`，每项步长 `0x40` = 64 字节）：

```text
entry_base(station, port) = 0x1000 + (station * 4 + port) * 0x40
```

有效索引范围：`0 <= port_idx < TOTAL_PORTS`（最大 `0x1000` ~ `0x23FF`）；越界访问读返回 `0`、写忽略。

| 相对偏移 | 名称 | 权限 | 位域定义 | 对应 PCIe Type 1 Config 寄存器 |
| :--- | :--- | :--- | :--- | :--- |
| `+0x00` | `PORT_CTRL` | RW | `[0]` `ENABLE` (1=使能, 0=禁用)<br>`[1]` `PORT_TYPE` (0=DSP, 1=USP)<br>`[7:2]` 保留 (0)<br>`[15:8]` `DOMAIN` (`0..255`)<br>`[20:16]` `DEV_NUM` (`0..31`)<br>`[31:21]` 保留 (0) | 写入 `PORT_TYPE` 时同步更新对应 Port 的 PCIe Cap `Device/Port Type`（`USP`/`DSP`）与 `Device ID` |
| `+0x04` | `BUS_NUM` | RW | `[7:0]` `PRIMARY_BUS`<br>`[15:8]` `SECONDARY_BUS`<br>`[23:16]` `SUBORDINATE_BUS`<br>`[31:24]` 保留 (0) | `0x18` Primary Bus<br>`0x19` Secondary Bus<br>`0x1A` Subordinate Bus |
| `+0x08` | `IO_WIN` | RW | `[7:0]` `IO_BASE`<br>`[15:8]` `IO_LIMIT`<br>`[31:16]` 保留 (0) | `0x1C` I/O Base<br>`0x1D` I/O Limit |
| `+0x0C` | `IO_UPPER` | RW | `[15:0]` `IO_BASE_UPPER16`<br>`[31:16]` `IO_LIMIT_UPPER16` | `0x30` I/O Base Upper 16<br>`0x32` I/O Limit Upper 16 |
| `+0x10` | `MEM_WIN` | RW | `[15:0]` `MEM_BASE`<br>`[31:16]` `MEM_LIMIT` | `0x20` Memory Base<br>`0x22` Memory Limit |
| `+0x14` | `PREF_WIN` | RW | `[15:0]` `PREF_BASE`<br>`[31:16]` `PREF_LIMIT` | `0x24` Prefetchable Memory Base<br>`0x26` Prefetchable Memory Limit |
| `+0x18` | `PREF_BASE_UPPER32` | RW | `[31:0]` 64-bit Prefetchable Base 高 32 位 | `0x28` Prefetchable Base Upper 32 |
| `+0x1C` | `PREF_LIMIT_UPPER32` | RW | `[31:0]` 64-bit Prefetchable Limit 高 32 位 | `0x2C` Prefetchable Limit Upper 32 |
| `+0x20` ~ `+0x3C` | `RESERVED` | RO | 保留，读返回 `0` | — |

### 2.3 双向同步与 Hot Reset 语义

- **Host 枚举 / Station Config Space 写入 -> LUT**：对任意 Port 执行 PCIe Config Write 时，`pcie-switch-port` 仅按写入偏移范围将 `Primary/Secondary/Subordinate Bus` 以及 `IO/Mem/PrefMem Base & Limit` 镜像到 LUT 对应表项。
- **Switch CPU 写 LUT -> Port**：
  - 写 `PORT_CTRL` 立即生效于后续 CFG 路由，并更新 Port 的 `PCI_EXP_FLAGS_TYPE` 与 `Device ID`。
  - 写 `BUS_NUM` / `IO_*` / `MEM_WIN` / `PREF_*` 会同步回写对应 Port 的 PCIe Config Space（保留硬件只读能力位如 `PCI_PREF_RANGE_TYPE_64`）并刷新桥映射。
- **Hot Reset（Secondary Bus Reset）与 LUT 清除**：
  - Root Port SBR 经桥以无 CPL 的单向 `PCIE_REMOTE_MSG_RESET (HOT)` 转发给 Switch USP，对入口 USP、同 domain 已使能 DSP 及下游 EP 执行 Non-Sticky Reset（复位非粘性寄存器与设备状态，保留 AER RWS/RW1CS/ROS 与 PCIe `LNKCTL2`/`LNKSTA2` 等 Sticky 寄存器）。
  - Switch USP SBR 对同 domain 已使能 DSP 及下游 EP 执行 Non-Sticky Reset（USP 自身不复位）；Switch DSP SBR 对其下游 EP 执行 Non-Sticky Reset（DSP 自身不复位）。
  - **Hot Reset 不会自动清除 LUT**；Switch CPU 可按需写 `CLR_PORT` / `CLR_DOMAIN` / `CLR_ALL` 清除对应 LUT 表项（仅清除 LUT 中的路由/窗口字段，不回写 Port PCIe Config Space 的 bus/window 寄存器；当 `CLR_CTRL=1` 时同步将对应 Port 类型/DID 恢复为 `DSP`）。

---

## 3. Station (`pcie-switch-station`) 寄存器布局

访问宽度：支持 1 / 2 / 4 字节（小端），直接映射各 Port 的 4 KiB PCIe Extended Configuration Space。

地址公式：

```text
port_cfg_addr(station, port, reg) = 0x10000 + station * 0x4000 + port * 0x1000 + reg
```

其中：
- `0 <= station < n`
- `0 <= port < 4`
- `0x000 <= reg < 0x1000`

各 Port 默认 PCIe 配置空间能力布局：
- `0x00` ~ `0x3F`：标准 PCI Type 1 Bridge Header（默认 VID `0x1b36`，USP DID `0x5357`，DSP DID `0x5358`）
- `0x50`：MSI Capability (64-bit)
- `0x60`：Bridge Subsystem Vendor/Device ID Capability
- `0x70`：PCI Express Capability v2（Upstream Port 或 Downstream Port）
- `0x100`：AER Extended Capability

---

## 4. JSON 配置文件示例

```json
{
  "num_stations": 2,
  "ports_per_station": 4,
  "ports": [
    { "station": 0, "port": 0, "enable": true, "domain": 0, "type": "usp", "dev_num": 0 },
    { "station": 0, "port": 1, "enable": true, "domain": 0, "type": "dsp", "dev_num": 2 },
    { "station": 1, "port": 0, "enable": true, "domain": 1, "type": "usp", "dev_num": 0 },
    { "station": 1, "port": 1, "enable": true, "domain": 1, "type": "dsp", "dev_num": 1 }
  ]
}
```

- 未在 `"ports"` 数组中列出的 Port 默认 `enable = false`、`type = "dsp"`、`domain = 0`、`dev_num = 0`。
- 校验规则：`1 <= num_stations <= 20`、`ports_per_station == 4`、同一 `domain` 内不允许重复使能多个 USP、同一 `domain` 内不允许重复使能相同 `dev_num` 的 DSP。
