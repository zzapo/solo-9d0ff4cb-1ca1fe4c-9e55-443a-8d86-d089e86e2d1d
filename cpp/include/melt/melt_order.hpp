// melt_order.hpp
// 双板夹持冰砖 · 分步试融工单引擎（C++17，无第三方依赖）。
//
// 在 melt_solver 的显式焓法（FTCS + 虚节点边界，r=0.45）基础上扩展为：
//   - 有限厚度砖体 [0, H]，左右两块板各自独立设置
//     “正温定温”或“断电绝热（零热流）”；
//   - 同一工单维护粗/细两档网格（默认 0.05 / 0.005 mm），各自独立推进；
//   - 每步给出步末冰芯厚、能量当量终态（断电平衡）冰芯厚与均温，
//     细档判定 留芯 / 余热将穿 / 已融穿，并插值报告累计融穿时刻；
//   - 工单状态可序列化落盘，支持无副作用预演、推进、回退到初态/历史步；
//   - 融穿封单后拒绝推进；回退到未穿历史步即重开；任何校验/求解错误
//     都在写盘前返回，现态不变。
//
// 纯标准 C++17；CLI 入口 orderCliMain 供 melt_cli order / melt_order 调用。
#ifndef MELT_ORDER_HPP
#define MELT_ORDER_HPP

#include <string>
#include <vector>

#include "melt/melt_solver.hpp" // melt::Properties

namespace melt {

// 边界模式
enum BoundaryKind {
    BOUNDARY_TEMP = 0,      // 正温定温板：T_c 为板温 ℃（必须 > 0）
    BOUNDARY_ADIABATIC = 1  // 断电绝热：零热流
};

struct BoundarySpec {
    int    kind = BOUNDARY_TEMP;
    double T_c  = 0.0; // kind==TEMP 时有效（℃，>0）

    bool isAdiabatic() const { return kind == BOUNDARY_ADIABATIC; }
};

struct StepSpec {
    BoundarySpec left;
    BoundarySpec right;
    double duration_s = 0.0; // 本步时长（>0）
};

// 工单与两档网格设置（初温 0℃ 纯冰，物性沿用原系统）
struct OrderConfig {
    double thickness_mm  = 6.0;    // 砖厚 H（mm）
    double dx_coarse_mm  = 0.05;   // 粗档网格（mm）
    double dx_fine_mm    = 0.005;  // 细档网格（mm）
    double fo_number     = 0.45;   // 显式傅里叶数 r=alpha*dt/dx^2 ∈ (0,0.5)
    Properties mat;                // alpha=0.14, c=4.2, L=334
};

// 细档判定码（以细档为准；粗档同样计算一份供对照）
enum VerdictCode {
    VERDICT_CORE_KEPT = 0,          // 留芯：平衡后仍有冰芯，均温 0℃
    VERDICT_RESIDUAL_WILL_BREAK = 1, // 余热将穿：步末仍有芯，但总焓足以全融
    VERDICT_PENETRATED = 2           // 已融穿：本步内两锋面相遇
};

const char* verdictCodeName(int code);   // "core_kept" / ...
const char* verdictCodeZh(int code);     // "留芯" / "余热将穿" / "已融穿"

// 单档网格在一步之后的报告
struct GridReport {
    double dx_mm = 0.0;
    double dt_s = 0.0;
    int    cell_count = 0;      // 节点数 N = round(H/dx)+1
    long   substeps = 0;
    double sim_time_s = 0.0;    // 实际积分时长 = substeps*dt
    double cumulative_time_s = 0.0; // 工单名义累计时刻（本步末，两档一致）

    double core_thickness_mm = 0.0; // 步末冰芯厚（亚格连续能量锋面间距）
    double core_locked_mm = 0.0;    // 网格锁定的零焓芯区节点跨度（对照）
    long   core_zero_nodes = 0;     // h≈0 的中心节点数

    double energy_depth_mm = 0.0;   // Σh·dx/L（能量当量融深口径）

    double equilibrium_core_mm = 0.0;   // 断电平衡终态冰芯厚 max(0,H-E/L)
    double equilibrium_mean_temp_c = 0.0; // 平衡均温（有芯时为 0℃）

    bool   penetrated = false;          // 本步内是否融穿
    double penetration_within_s = -1.0; // 步内融穿时刻（插值）
    double penetration_time_s = -1.0;   // 累计融穿时刻（插值，全局钟）

    int    verdict = VERDICT_CORE_KEPT;
};

// 一步在两档上的完整结果
struct StepResult {
    int    index = 0;
    double cumulative_time_s = 0.0;
    GridReport coarse;
    GridReport fine;
    int    verdict = VERDICT_CORE_KEPT; // 取细档
    double penetration_time_s = -1.0;   // 细档累计融穿时刻（未穿为 -1）
};

// 某一档网格的完整场状态（用于续算与检查点）
struct GridState {
    double dx_mm = 0.0;
    double dt_s = 0.0;
    int    cell_count = 0;
    double sim_clock_s = 0.0;
    std::vector<double> h; // 单位质量比焓场，初值全 0（0℃ 纯冰）
};

struct Checkpoint {
    int    step = 0;          // 0 = 初态
    double cumulative_s = 0.0;
    GridState coarse;
    GridState fine;
};

struct StepRecord {
    int         index = 0;
    BoundarySpec left;
    BoundarySpec right;
    double       duration_s = 0.0;
    double       cum_start_s = 0.0;
    double       cum_end_s = 0.0;
    StepResult   result;
};

struct Order {
    std::string schema = "melt-work-order/1";
    std::string id;
    std::string title;
    std::string created_at;
    std::string updated_at;
    OrderConfig config;
    std::string status = "active"; // active | sealed
    int         current_step = 0;
    double      sealed_at_s = -1.0;
    std::vector<StepRecord> steps;
    std::vector<Checkpoint> checkpoints; // checkpoints[0] 为初态
};

// ---------- 校验（空串通过，否则为中文错误） ----------
std::string validateOrderConfig(const OrderConfig& cfg);
std::string validateStepSpec(const StepSpec& step, const OrderConfig& cfg);
std::string validateRollback(const Order& order, int toStep);

// ---------- 核心求解 ----------
// 在给定网格状态上推进一个工单步（原地更新 state.h / sim_clock），返回该档报告。
// cumBeforeNominal 为本步开始时的名义累计时刻，用于累计融穿时刻。
GridReport advanceGrid(GridState& state, const OrderConfig& cfg,
                       const StepSpec& step, bool fineGrid,
                       double cumBeforeNominal);

// 无副作用预演：从当前检查点复制两档状态计算，返回一步结果，不修改 order。
StepResult previewStep(const Order& order, const StepSpec& step);

// 推进并提交：成功时追加 step 记录与检查点、更新封单状态；
// 失败（已封单/参数非法）返回非空错误且 order 不变。
std::string commitStep(Order& order, const StepSpec& step,
                       const std::string& nowIso);

// 批量推进（性能/一次性跑单）：依次提交；遇封单或错误即停，
// 已成功的步保留在 order 中（调用方负责落盘）。返回错误串（空=全部成功）。
std::string commitSteps(Order& order, const std::vector<StepSpec>& steps,
                        const std::string& nowIso,
                        std::vector<StepResult>* outResults = nullptr);

// 回退到第 toStep 步之后的状态（0=初态）；截断其后的记录/检查点并解封。
std::string rollbackOrder(Order& order, int toStep, const std::string& nowIso);

// ---------- 持久化（JSON，含两档焓场检查点） ----------
std::string orderToJson(const Order& order);
bool orderFromJson(const std::string& text, Order& order, std::string& err);

// 生成工单 ID 与 UTC 时间戳
std::string newOrderId();
std::string nowIsoUtc();

// ---------- CLI 入口（melt_order 可执行文件与 melt_cli order 子命令共用） ----------
// 参数不含 argv[0]：支持 --state=PATH 或 --state PATH、--action=...、
// --request=JSON / --request-file=PATH / --request-stdin。
// 返回进程退出码（0 成功，2 用法/校验/IO 错误）；结果 JSON 打印到 stdout。
int orderCliMain(int argc, char** argv);

// 内置验收剧本（题目三组硬性工况），输出 JSON 锚点并返回是否全部在容差内。
int orderSelftest();

} // namespace melt

#endif // MELT_ORDER_HPP
