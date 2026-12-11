// melt_solver.hpp
// 一维半无限冰层融冰求解库
//
// 物理模型（与试验约定一致）：
//   - 冰样初温 0 ℃，按一维半无限介质处理，两相等密度，融水只传导热量；
//   - 壁面（加热板）分段定温：[0, t_cool) 为初始板温 T1，[t_cool, t_off) 为降温板温 T2，
//     两段板温均 > 0 ℃；t_off 断电后加热面绝热（Neumann 零通量）；
//   - 显式焓法（FTCS + 虚节点边界），能量严格守恒；
//   - 最终融深按“能量当量融深”定义：进入域内的总热量 / (rho L)。
//     断电后域绝热，热量不再流失，潜热平台全部转化后界面即停在该位置，
//     故最终融深 = 域内单位面积总焓 / L（密度在等密度假设下约去）。
//
// 纯标准 C++17，无第三方依赖，可静态或动态链接，另提供 extern "C" 接口（melt_capi.h）。
#ifndef MELT_SOLVER_HPP
#define MELT_SOLVER_HPP

#include <string>
#include <vector>

namespace melt {

// 物性参数（缺省值即题目给定值）
struct Properties {
    double alpha = 0.14;  // 水热扩散率 mm^2/s
    double c     = 4.2;   // 比热 J/(g·K)
    double L     = 334.0; // 冰熔化潜热 J/g
};

// 试验工况与计算设置
struct CaseInput {
    // 工况（网页可填）
    double T1        = 40.0;  // 初始板温 ℃（>0）
    double tCool     = 100.0; // 降温时刻 s
    double T2        = 5.0;   // 降温后板温 ℃（>0）
    double targetLo  = 4.05;  // 目标融深下限 mm
    double targetHi  = 4.18;  // 目标融深上限 mm

    // 定时器档位
    double timerFirst = 30.0;  // 首档 s
    double timerStep  = 30.0;  // 档距 s
    int    timerCount = 10;    // 档位数（30..300 共 10 档）

    // 数值设置
    double dx         = 0.05;  // 空间分辨率 mm
    double endTime    = 300.0; // 每档模拟到的时刻 s
    double domainLen  = 12.0;  // 计算域长度 mm（须足够大，见 warnings）
    double foNumber   = 0.45;  // 显式傅里叶数 r = alpha*dt/dx^2（<0.5 稳定）
    Properties mat;
};

// 单个断电档位的结果
struct CutoffResult {
    double cutoffTime   = 0.0; // 断电时刻 s
    double finalDepth   = 0.0; // 最终融深（能量当量）mm
    double frontAtEnd   = 0.0; // endTime 时刻液相分数插值界面 mm（参考量，受网格锁影响）
    bool   qualified    = false; // 细档判定时是否落入目标区间
};

// 一次完整扫描的结果
struct SweepResult {
    double dx = 0.0;
    double timeStep = 0.0;
    long   stepsPerCase = 0;
    int    cellCount = 0;
    std::vector<CutoffResult> rows;
    std::vector<std::string> warnings; // 远场受扰、参数异常等告警
};

// 参数校验；空字符串表示通过，否则为错误信息
std::string validate(const CaseInput& in);

// 单个断电档位模拟（独立工况：该档位断电后壁面绝热，模拟到 endTime）
CutoffResult simulateCutoff(const CaseInput& in, double cutoffTime);

// 对全部定时器档位扫描；markQualified=true 时按目标区间标记合格档
SweepResult runSweep(const CaseInput& in, bool markQualified = true);

} // namespace melt

#endif // MELT_SOLVER_HPP
