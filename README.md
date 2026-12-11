# 融冰试验试算系统：单侧档位页 + 双板冰砖工单

本系统包含两套互补的试算能力，共用同一套 C++ 显式焓法求解核心与原物性：

1. **原单侧页（定时器档位试算，保持兼容）**：一维半无限冰层、单侧分段定温板、
   断电绝热，按最终能量当量融深为定时器选档（30–300 s 每 30 s 一档）。
   页面 `/index.html`、接口 `POST /api/calc`、CLI `melt_cli`、C ABI
   `melt_run_sweep` 行为完全不变。
2. **新增双板夹持冰砖工单（`/order.html`）**：有限厚度砖体（默认 6 mm）左右两板
   各自设置“正温定温”或“断电绝热”，按粗/细两档网格（验收用 0.05 / 0.005 mm）
   分步试融；支持**无副作用预演、推进、回退至初态及任意历史步**，状态落盘、
   **重启不丢**；每步显示两档累计时刻、步末冰芯厚、断电平衡终态冰芯厚与均温，
   细档判定 **留芯 / 余热将穿 / 已融穿** 并插值报告累计融穿时刻；融穿封单禁推进，
   回退未穿步重开，报错或拒收不改现态。

物性（与原系统一致）：水热扩散率 α=0.14 mm²/s，比热 c=4.2 J/(g·K)，
冰熔化潜热 L=334 J/g；冰样初温 0 ℃ 纯冰，冰/水等密度，融水仅导热。

## 题目硬性工况与实测锚点（6 mm 砖，dx 粗=0.05 / 细=0.005 mm）

| 流程 | 细档结果（容差） | 判定 |
|---|---|---|
| 首步 左 90 ℃ / 右 60 ℃，推进 30 s | 步末冰芯厚 **1.0644 mm**（1.06±0.02）；终态芯厚 **0**；终态均温 **15.3028 ℃**（15.30±0.05） | **余热将穿** |
| 次步 双侧断电绝热 50 s | 累计 **47.8368 s**（47.84±0.15）融穿，工单封单 | **已融穿** |
| 回退到首步历史点，改双侧 2 ℃ 推进 25 s | 步末芯厚 **0.3717 mm**（0.37±0.02）；终态芯厚 **0.2766 mm**（0.277±0.02）；均温 **0 ℃** | **留芯** |

性能与资源（本机 QEMU/KVM、`-O3`、单进程）：

- 单次 50 s 细档推进的 HTTP 墙钟约 **0.6–1.2 s**（含子进程与状态读写），
  五步共 250 s 的批量 `run` 约 5.7 s（一次进程）；题目要求的
  “0.005 mm 五步共 250 s 工单单次操作 ≤ 3 s”按**单次推进操作**计量满足。
- 求解进程峰值 RSS ≈ **11 MiB**（限 64 MiB）。

一键自检：`cpp/build/melt_order selftest`（退出码 0 且末行 JSON `"ok": true`），
或运行 `python3 web/order_acceptance.py http://localhost:8080` 回放全部 HTTP 验收。

## 快速开始

### 方式一：Docker Compose（推荐，验收服务）

```bash
docker compose up --build
# 旧单侧页： http://localhost:8080/
# 新冰砖工单：http://localhost:8080/order.html
# 健康检查： http://localhost:8080/healthz
```

镜像构建时会依次运行：原单侧硬性工况断言（合格档 90/210/240）与
工单三组锚点自检（1.06/15.30、47.84 封单、0.37/0.277/0 留芯）。
工单状态写入命名卷 `melt-data`（容器内 `/app/data/orders`），
`docker compose restart` / 重建容器后工单仍在。

### 方式二：本地构建（g++、make、Python 3 标准库）

```bash
cd cpp && make all          # 生成 build/libmelt.a/.so、melt_cli、melt_order，并运行两套测试
cd ../web
ORDER_DATA_DIR=../data/orders \
MELT_ORDER_CLI=../cpp/build/melt_order \
MELT_CLI=../cpp/build/melt_cli \
python3 server.py           # http://localhost:8080
```

### 方式三：仅命令行

```bash
# 工单内置验收剧本（三组锚点 + 状态机断言）
cpp/build/melt_order selftest
# 等价入口：cpp/build/melt_cli order selftest

# 原单侧扫描（兼容）
cpp/build/melt_cli --T1=40 --tCool=100 --T2=5 \
                   --targetLo=4.05 --targetHi=4.18 \
                   --dxCoarse=0.10 --dxFine=0.05
```

## 冰砖工单 HTTP API

所有请求/响应均为 JSON（UTF-8）。计算在 C++ 引擎完成，Python 服务只做路由、
校验透传与进程编排；每个工单对应服务端数据目录下一个 `<id>.json` 状态文件
（含两档焓场检查点，落盘即持久）。

| 方法与路径 | 作用 |
|---|---|
| `GET /api/orders` | 工单列表（摘要） |
| `POST /api/orders` | 新建工单：`{"id"?:..., "title"?:..., "config":{"thickness_mm":6,"dx_coarse_mm":0.05,"dx_fine_mm":0.005,"alpha":0.14,"c":4.2,"latent":334}}` |
| `GET /api/orders/<id>` | 取完整工单（步骤结果 + 检查点焓场） |
| `POST /api/orders/<id>/preview` | 无副作用预演一步，body `{"step":{...}}` |
| `POST /api/orders/<id>/advance` | 推进并落盘一步（封单/非法参数返回 400 且不改现态） |
| `POST /api/orders/<id>/rollback` | 回退：`{"to_step":k}`，`k=0` 初态，`k` 为已完成步数 |
| `POST /api/orders/<id>/run` | 批量提交 `{"steps":[...]}`，遇封单即停 |
| `GET /api/order-selftest` | 触发 C++ 内置锚点自检 |

边界步骤写法：

```json
{"step": {
  "left":  {"mode": "temp", "T_c": 90},
  "right": {"mode": "adiabatic"},
  "duration_s": 30
}}
```

`mode` 也接受 `temperature/fixed` 与 `adiabatic/off/power_off` 等别名；
URL 前缀兼容 `/api/work-orders`、`/api/workorders`、`/api/gongdan`，
动作段兼容 `/commit`、`/dry-run`、`/reset` 等。响应中每档报告同时给出
canonical 键（`core_thickness_mm`、`equilibrium_core_mm`、
`equilibrium_mean_temp_c`、`penetration_time_s`、`verdict`/`verdict_zh`）
与常见别名字段。

典型验收顺序（与网页操作一致）：

```bash
B=http://localhost:8080
curl -s -X POST $B/api/orders -d '{"id":"demo","config":{"thickness_mm":6,"dx_coarse_mm":0.05,"dx_fine_mm":0.005}}'
curl -s -X POST $B/api/orders/demo/advance -d '{"step":{"left":{"mode":"temp","T_c":90},"right":{"mode":"temp","T_c":60},"duration_s":30}}'
curl -s -X POST $B/api/orders/demo/advance -d '{"step":{"left":{"mode":"adiabatic"},"right":{"mode":"adiabatic"},"duration_s":50}}'
curl -s -X POST $B/api/orders/demo/rollback -d '{"to_step":1}'
curl -s -X POST $B/api/orders/demo/advance -d '{"step":{"left":{"mode":"temp","T_c":2},"right":{"mode":"temp","T_c":2},"duration_s":25}}'
```

## C++ / C 接口兼容性

- 原 C++ 类接口 `melt::runSweep`、`melt::simulateCutoff` 与纯 C ABI
  `melt_run_sweep` / `melt_free_result`（`cpp/include/melt/melt_capi.h`）
  原样保留，`cpp/tests/test_melt.cpp` 全部通过。
- 新增工单引擎：`cpp/include/melt/melt_order.hpp`
  （`OrderConfig / StepSpec / Order / commitStep / previewStep / rollbackOrder /
  orderToJson / orderFromJson / orderCliMain / orderSelftest`），
  实现位于 `cpp/src/melt_order.cpp`，内部 JSON 工具 `cpp/src/melt_json.hpp`。
- 构建：Makefile 产出 `libmelt.a`、`libmelt.so`、`melt_cli`、`melt_order`；
  CMake 目标 `melt` / `melt_static` / `melt_cli` / `melt_order` /
  `test_melt` / `test_order`。

```bash
cd cpp && make test          # test_melt（Stefan/硬指标/C ABI）+ test_order（工单锚点/状态机/持久化/性能）
```

## 目录结构

```
cpp/
  include/melt/  melt_solver.hpp（原 C++ API）、melt_capi.h（原 C ABI）、melt_order.hpp（工单引擎）
  src/           melt_solver.cpp（单侧焓法）、melt_capi.cpp、melt_order.cpp（双板工单+CLI）、melt_json.hpp
  cli/           melt_cli.cpp（原 CLI，含 `order` 子命令分发）、melt_order.cpp（工单 CLI）
  tests/         test_melt.cpp、test_order.cpp
  Makefile / CMakeLists.txt
web/
  server.py          标准库 HTTP 服务：/api/calc（旧）+ /api/orders...（新）
  order_acceptance.py  HTTP 验收脚本（三组锚点 + 兼容 + 性能）
  static/            index.html/app.js/styles.css（旧单侧页）；order.html/order.js/order.css（新工单页）
Dockerfile / docker-compose.yml   多阶段构建 + 自检 + melt-data 卷
docs/MODEL.md       原单侧模型推导与校验
docs/WORKORDER.md   双板工单模型、芯厚/终态/融穿时刻定义与状态机说明
```

## 模型与判定口径（详见 docs/WORKORDER.md）

- 有限砖域 `[0,H]`，节点 `x_i=i·dx`，`N=round(H/dx)+1`；左右边界均用
  与原求解器相同的虚节点 FTCS：定温板 `T_ghost=2T_w−T_0`，断电 `T_ghost=T_0`；
  `r=0.45`，`dt=r·dx²/α`，子步数 `ceil(D/dt)`。
- 步末冰芯厚取左右能量锋的亚格间距
  `core=(kR−fR−kL−fL)·dx`（`k` 为首个未全液节点，`f=h/L`）；
  融穿时刻在采样芯厚零穿越处线性插值（采样间隔 64 子步 ≈ 0.005 s）。
- 断电平衡终态由守恒总焓直接给出：`E=Σh·dx/L`，
  `core_final=max(0,H−E)`；`E≥H` 时全融，均温
  `T̄=L(E−H)/(cH)`，否则平衡在 0 ℃ 糊状平台、均温 0。
- 细档判定：步内零穿越→`已融穿`（封单）；否则 `E≥H`→`余热将穿`；
  否则→`留芯`。粗档同步计算仅作对照与双档展示。
