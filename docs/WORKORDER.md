# 双板夹持冰砖工单模型与接口说明

本文档描述新增的“冰砖工单”能力：在原单侧半无限焓法求解器
（见 `docs/MODEL.md`）基础上扩展为**有限厚度、双边界、分步、有状态**的
工单引擎，实现跨步余热跟踪与停电后冰芯存留判定。

## 1. 物理与离散

- 砖厚 `H`（验收工况 6 mm），初温均匀 0 ℃ 纯冰，初始比焓场 `h_i=0`
  （以 0 ℃ 冰为焓零点）。物性沿用原系统：`α=0.14 mm²/s`、`c=4.2 J/(g·K)`、
  `L=334 J/g`，冰/水等密度，融水仅导热。
- 网格 `dx` 可取粗档 0.05 mm 与细档 0.005 mm；节点
  `x_i = i·dx，i=0..N-1`，`N = round(H/dx)+1`，左右板分别位于节点 0 与 `N-1`。
- 每步左右边界独立取：
  - 正温定温：虚节点 `T_{-1}=2T_L−T_0`（右侧 `T_N=2T_R−T_{N-1}`）；
  - 断电绝热：虚节点等于边界节点温度（零热流）。
- 时间步 `dt = r·dx²/α`，`r=0.45`；每步子步数
  `n = round(ceil(D/dt))`，与原求解器同一约定。更新式：

  ```
  T_i = min(0, h_i/c) + max(0, (h_i−L)/c)      // 分段焓-温关系（无分支恒等式）
  h_i^{n+1} = h_i^n + r·c·(T_{i-1} − 2T_i + T_{i+1})
  ```

  边界节点用虚节点形式写入同一 stencil；内部循环与温度循环均按可向量化形式
  编写（`-O3` 下 SSE 向量化）。该双边界内核在三组锚点上与参考显式格式
  逐位一致到展示精度（A 终态均温 15.3028、B 融穿 47.8368、C 终态芯厚 0.2766）。

## 2. 输出量定义

### 2.1 步末冰芯厚 `core_thickness_mm`

离散场在每个锋面只有一个“未全液”糊状节点（`h<L`）。设左/右首个未全液节点
索引为 `kL/kR`，其液相分数 `f=clamp(h/L,0,1)`，则亚格能量锋坐标为

```
x_L = (kL + fL)·dx
x_R = (kR − fR)·dx
core = x_R − x_L = (kR − fR − kL − fL)·dx
```

另输出网格锁定对照量 `core_locked_mm=(zLast−zFirst)·dx`
（`h≤1e-9` 的中心零焓节点跨度）与 `core_zero_nodes`。

验收细档实测：A 步末 1.0644 mm（规格 1.06±0.02；锁定值恰为 1.0600），
C 步末 0.3717 mm（规格 0.37±0.02；零焓节点数 74 → 0.3700）。

### 2.2 断电平衡终态冰芯厚与均温

每步结束后，系统可被视为双侧断电、域绝热的封闭能量系统，总焓守恒。
按原系统的能量当量口径：

```
E/L = (Σ_i h_i · dx) / L          // energy_depth_mm
core_final = max(0, H − E/L)      // equilibrium_core_mm
```

- 若 `E/L < H`：平衡后仍有冰芯，体系停在 0 ℃ 潜热平台，
  `equilibrium_mean_temp_c = 0`；
- 若 `E/L ≥ H`：全部熔化，剩余显热给出均匀终温
  `T̄ = L·(E/L − H)/(c·H)`。

实测：A `E/L=7.15458 > 6` → 终态芯 0、`T̄=15.3028 ℃`（规格 15.30±0.05）；
C `E/L=5.72339 < 6` → 终态芯 `0.2766 mm`（规格 0.277±0.02）、`T̄=0`。

### 2.3 融穿时刻与判定

融穿指两锋面相遇、连续芯厚归零。热循环保持紧凑，芯厚每 64 个子步采样一次
（细档采样间隔 ≈ 0.0051 s，远小于 ±0.15 s 容差），在相邻采样点间对零穿越
做线性插值，得到**步内融穿时刻** `penetration_within_s` 与
**累计融穿时刻** `penetration_time_s = 本步名义起点时刻 + 步内时刻`。
必要时末采样点取步末完整统计。

细档判定（`verdict`）：

| 码 | 中文 | 条件 | 工单动作 |
|---|---|---|---|
| `penetrated` | 已融穿 | 本步内芯厚零穿越 | 置 `status=sealed`，记录 `sealed_at_s`，禁止再推进 |
| `residual_will_break` | 余热将穿 | 本步未穿，但 `E/L ≥ H`（断电平衡后全融且均温 >0） | 可继续下一步（如断电平衡段） |
| `core_kept` | 留芯 | `E/L < H`，平衡后仍有芯、均温 0 | 可继续 |

粗档始终计算同一份报告用于双档对照；工单级判定与封单只以**细档**为准。

## 3. 工单状态机与持久化

状态文件 `<data_dir>/<id>.json`（HTTP 层 `ORDER_DATA_DIR`，容器内
`/app/data/orders` 挂命名卷 `melt-data`）：

```jsonc
{
  "schema": "melt-work-order/1",
  "id": "...", "title": "...", "created_at": "...", "updated_at": "...",
  "config": {"thickness_mm": 6, "dx_coarse_mm": 0.05, "dx_fine_mm": 0.005,
             "fo_number": 0.45, "alpha": 0.14, "c": 4.2, "latent": 334},
  "status": "active|sealed", "current_step": 2, "sealed_at_s": 47.8368,
  "steps": [ { "index", "left", "right", "duration_s",
               "cumulative_start_s", "cumulative_end_s", "result": {coarse, fine} } ],
  "checkpoints": [ { "step": 0, "cumulative_s": 0,
                     "coarse": {dx_mm, dt_s, cell_count, sim_clock_s, h:[...]},
                     "fine":   { ... } }, ... ]
}
```

- `checkpoints[0]` 是初态（两档全零焓场）；第 k 个检查点是第 k 步提交后的场。
- **preview**：复制当前检查点的两档场计算，只返回 `StepResult`，不写文件。
- **advance**：先做封单检查与参数校验（全部在任何修改/写盘之前），
  再在当前检查点副本上推进两档，追加 step 记录与新检查点，原子替换写盘
  （`*.tmp` + `rename`），并对 `<id>.json.lock` 加 `flock` 串行化。
- **rollback(to_step=k)**：截断 `steps` 到前 k 条、`checkpoints` 到 k+1 个，
  `status` 复位 `active`、清除封单时刻——回退到未穿历史步即重开；
  之后 advance 用新参数追加，形成新分支（验收 C 步即回退到 k=1 后改参）。
- 任何校验/求解/IO 错误都返回 `{"ok":false,"error":...}`（CLI 退出码 2，
  HTTP 400/404/5xx），且**不写状态文件**，现态不变；HTTP 层出错后前端会
  重新 GET 权威状态。

## 4. 接口

### CLI（C++ 引擎，无第三方依赖）

```
melt_order --state <order.json> --action create|get|preview|advance|rollback|run
           [--request '<json>'] [--request-file f] [--request-stdin]
melt_order selftest
```

`melt_cli order ...` 是同一入口的子命令分发；不带 `order` 时
`melt_cli` 保持原单侧扫描行为与输出不变。

请求体：

- create：`{"id"?, "title"?, "config":{...}}`（配置也可平铺在顶层）；
- preview/advance：`{"step":{left,right,duration_s}}`（也可直接把 step 作为请求体）；
- rollback：`{"to_step":k}`（兼容 `to/step/target` 与 `"initial"/"first"` 等）；
- run：`{"steps":[step,...]}`，遇封单或非法步即停且整批不写盘。

### HTTP（`web/server.py`，Python 标准库）

见 `README.md` 的 API 表与 `web/order_acceptance.py`。路由前缀兼容
`/api/orders`、`/api/order`、`/api/work-orders`、`/api/workorders`、
`/api/gongdan`；动作段兼容 `preview/commit/advance/rollback/reset/run` 等；
响应在 canonical 键之外补充 `core_mm / ice_core_mm / final_core_mm /
mean_temp_c / breakthrough_time_s` 等别名并把细档字段平铺到结果顶层。

## 5. 验收剧本与性能

`melt_order selftest` 与 `cpp/tests/test_order.cpp`、
`web/order_acceptance.py` 三处分别在 C++ API、进程 CLI、HTTP 三个层级
回放同一剧本：

1. 建单 6 mm / 0.05 / 0.005；
2. A：90/60 ℃ × 30 s → 1.0644 mm、终态 0 mm、15.3028 ℃、余热将穿；
3. B：双侧绝热 × 50 s → 47.8368 s 融穿封单；封单后推进被拒且现态不变；
4. 回退 `to_step=1`；C：双侧 2 ℃ × 25 s → 0.3717 mm、终态 0.2766 mm、
   0 ℃、留芯。

资源：细档 `dt≈8.0357e-5 s`、N=1201；50 s 单步约 62.2 万子步，
优化向量化内核下单次推进 CLI 墙钟 0.6–1.2 s（HTTP 含子进程编排同量级，
阈值 3 s）；求解进程峰值 RSS ≈ 11 MiB（阈值 64 MiB）。
五步 250 s 一次批量约 5.7–6.4 s（单进程串行两档），网页/API 的
“单次操作”对应单步推进。
