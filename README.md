# 融冰试验定时器档位试算系统

恒温板断电后，槽内热水仍会继续融冰。本系统按**最终融深**为定时器选档：
给定初始板温、降温时刻、降温后板温与目标融深区间，计算每个断电档位
（30–300 s，每 30 s 一档）对应的最终融深，并在细空间分辨率下标出全部合格时刻。

## 物理与数值模型

- 冰样按初温 **0 ℃ 的一维半无限冰层**处理；冰、融水等密度，融水只传导热量（无对流）。
- 壁面分段定温：`[0, t_cool)` 为初始板温 T₁，`[t_cool, t_off)` 为降温板温 T₂，两段均 > 0 ℃。
- `t_off` 断电后加热面**绝热**（零热流），域内热量继续向界面传导直至潜热耗尽。
- 物性：水热扩散率 α=0.14 mm²/s，比热 c=4.2 J/(g·K)，冰熔化潜热 L=334 J/g。
- 数值方法：**显式焓法（FTCS + 虚节点边界）**，见 `docs/MODEL.md`。
- 最终融深采用**能量当量融深** `s_final = 域内单位面积总焓 / L`：断电后域绝热，
  进入的总热量全部用于显热升温和潜热熔化，潜热平台完全转化后的平衡界面位置即该值。

### 精度验证

- 与 Stefan 相似解（牛顿法求根）对照，能量当量融深相对误差 < 0.02%（dx=0.05 mm）。
- 网格收敛：dx 0.05 与 0.025 mm 的 120 s 终深差 < 0.002 mm。
- 题目硬性工况（T₁=40 ℃，t_cool=100 s，T₂=5 ℃，目标 4.05–4.18 mm）：
  - 合格断电时刻为 **90、210、240 s**（粗、细两档分辨率结论一致）；
  - 120 s 断电的最终融深 **3.9145 mm**，落在 3.915 ± 0.02 mm 内。

## 目录结构

```
cpp/
  include/melt/   melt_solver.hpp（C++ API）、melt_capi.h（纯 C ABI）
  src/            求解库实现
  cli/            melt_cli 命令行（输出 JSON）
  tests/          验收测试（Stefan 解析解 + 硬性指标）
  Makefile / CMakeLists.txt
web/
  server.py       标准库 HTTP 服务，子进程调用 melt_cli
  static/         前端页面（双分辨率并列表格 + 融深曲线）
Dockerfile        多阶段构建（gcc 编译 → python-slim 运行）
docker-compose.yml
docs/MODEL.md     模型推导与校验细节
```

## 快速开始

### 方式一：Docker Compose（推荐）

```bash
docker compose up --build
# 浏览器打开 http://localhost:8080
```

镜像构建时会先跑一次求解自检（断言合格档为 90/210/240），并配置健康检查。

### 方式二：本地构建（需要 g++、make、Python 3）

```bash
cd cpp
make all          # 生成 build/libmelt.a、libmelt.so、melt_cli，并运行测试
cd ../web
MELT_CLI=../cpp/build/melt_cli python3 server.py
# 打开 http://localhost:8080
```

### 方式三：仅命令行

```bash
cpp/build/melt_cli --T1=40 --tCool=100 --T2=5 \
                   --targetLo=4.05 --targetHi=4.18 \
                   --dxCoarse=0.10 --dxFine=0.05
```

## C++ 台架链接

求解库无第三方依赖、纯 C++17，同时提供 C++ 类接口和 `extern "C"` ABI：

```cpp
#include "melt/melt_solver.hpp"
melt::CaseInput in;                 // 默认即题目工况
auto sweep = melt::runSweep(in);    // 扫描全部定时器档位
```

或纯 C：

```c
#include "melt/melt_capi.h"
melt_case_t c = { /* ... */ };
melt_result_t r;
melt_run_sweep(&c, &r);
melt_free_result(&r);
```

链接方式（静态库优先，避免运行期依赖）：

```bash
g++ bench.cpp cpp/build/libmelt.a -o bench          # C++
gcc  bench.c   cpp/build/libmelt.a -lstdc++ -o b    # C 静态
gcc  bench.c  -Lcpp/build -lmelt -lstdc++ -o b      # C 动态
```

CMake 集成：`add_subdirectory(cpp)` 后链接目标 `melt`（动态）或 `melt_static`。

## 验收测试

```bash
cd cpp && make test
```

覆盖：Stefan 解析解精度、题目两个硬性指标、网格收敛性、参数校验、C 接口冒烟。
