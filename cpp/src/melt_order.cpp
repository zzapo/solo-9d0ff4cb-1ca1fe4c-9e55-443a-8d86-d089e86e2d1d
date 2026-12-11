// melt_order.cpp
// 双板夹持冰砖分步试融工单引擎：显式焓法双边界内核 + 工单状态机 + JSON/CLI。
#include "melt/melt_order.hpp"

#include "melt_json.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <mutex>
#include <random>
#include <sstream>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>

namespace melt {

using meltjson::Value;

namespace {

constexpr double EPS_H = 1e-9;

// ---------------- 小工具 ----------------

std::string jnum(double x) { return meltjson::num(x); }
std::string jstr(const std::string& s) { return "\"" + meltjson::escapeString(s) + "\""; }
std::string jnumOrNull(double x) { return x < 0.0 ? "null" : jnum(x); }

double clamp01(double x) { return std::max(0.0, std::min(1.0, x)); }

// 与 melt_solver.cpp 完全一致的焓→温映射（对 h>=0 的工况与
// min(0,h/c)+max(0,(h-L)/c) 等价；后者无分支、可向量化）。
inline double temperatureFast(double h, double invC, double L) {
    return std::min(0.0, h * invC) + std::max(0.0, (h - L) * invC);
}

// 连续冰芯厚度：左/右两侧第一个“未全液”节点 kL/kR（h<L），
// 以该糊状格液相分数 f=h/L 做亚格能量锋定位：
//   左能量锋坐标 xL=(kL+fL)*dx
//   右能量锋坐标 xR=(kR-fR)*dx
//   芯厚 = xR-xL
double coreMetric(const std::vector<double>& h, double dx, double L) {
    const int N = static_cast<int>(h.size());
    int kL = -1, kR = -1;
    double fL = 0.0, fR = 0.0;
    for (int i = 0; i < N; ++i) {
        if (h[i] < L - 1e-9) { kL = i; fL = clamp01(h[i] / L); break; }
    }
    for (int i = N - 1; i >= 0; --i) {
        if (h[i] < L - 1e-9) { kR = i; fR = clamp01(h[i] / L); break; }
    }
    if (kL < 0 || kR < 0 || kR < kL) return 0.0;
    return (static_cast<double>(kR) - fR - static_cast<double>(kL) - fL) * dx;
}

// 网格锁定芯区统计：h≈0 的中心零焓节点区间
void lockedCoreStats(const std::vector<double>& h, double dx,
                      long& zeroNodes, double& lockedMm) {
    int zFirst = -1, zLast = -1;
    long zc = 0;
    for (int i = 0; i < static_cast<int>(h.size()); ++i) {
        if (h[i] <= EPS_H) {
            if (zFirst < 0) zFirst = i;
            zLast = i;
            ++zc;
        }
    }
    zeroNodes = zc;
    lockedMm = (zFirst >= 0 && zLast >= zFirst)
                   ? static_cast<double>(zLast - zFirst) * dx
                   : 0.0;
}

GridState makeInitialState(const OrderConfig& cfg, bool fine) {
    const double dx = fine ? cfg.dx_fine_mm : cfg.dx_coarse_mm;
    GridState st;
    st.dx_mm = dx;
    st.dt_s = cfg.fo_number * dx * dx / cfg.mat.alpha;
    st.cell_count = static_cast<int>(std::lround(cfg.thickness_mm / dx)) + 1;
    st.sim_clock_s = 0.0;
    st.h.assign(st.cell_count, 0.0); // 初温 0℃ 纯冰：h=0
    return st;
}

// 从 JSON 值解析边界设置（兼容 mode 字符串/kind 整数/常见别名）
bool boundaryFromValue(const Value& v, BoundarySpec& out, std::string& err) {
    if (v.type == Value::Null) { out.kind = BOUNDARY_ADIABATIC; return true; }
    if (v.type != Value::Obj) { err = "边界须为对象 {mode,T_c}"; return false; }
    std::string mode = v.strAny({"mode", "type", "state", "kind_name"}, "");
    int kind = static_cast<int>(v.numAny({"kind", "boundary_kind"}, -1.0));
    double T = v.numAny({"T_c", "T", "temperature", "temp", "plate_T", "T_degC"}, 0.0);
    // 扁平别名：off / adiabatic / power_off 布尔
    bool off = v.boolAny({"adiabatic", "off", "power_off", "poweroff", "insulated"}, false);
    std::string ml = mode;
    for (char& ch : ml) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (off || ml == "adiabatic" || ml == "off" || ml == "poweroff" ||
        ml == "power_off" || ml == "insulated" || ml == "zero_flux" || kind == 1) {
        out.kind = BOUNDARY_ADIABATIC;
        out.T_c = 0.0;
        return true;
    }
    if (ml == "temp" || ml == "temperature" || ml == "fixed" || ml == "constant" ||
        ml == "plate" || ml == "heated" || kind == 0 || (mode.empty() && T > 0.0)) {
        out.kind = BOUNDARY_TEMP;
        out.T_c = T;
        if (!(T > 0.0)) { err = "正温板温度必须 > 0 ℃（断电请选择 adiabatic）"; return false; }
        return true;
    }
    if (mode.empty() && T == 0.0) { // 未明确时按断电处理？严格起见报错
        err = "无法识别边界设置：需给出正温 T 或断电绝热模式";
        return false;
    }
    err = "未知边界模式：" + mode;
    return false;
}

bool stepFromValue(const Value& v, StepSpec& out, std::string& err) {
    if (v.type != Value::Obj) { err = "步骤须为 JSON 对象"; return false; }
    double dur = v.numAny({"duration_s", "duration", "dur", "time_s", "seconds", "t"}, -1.0);
    if (!(dur > 0.0)) { err = "步骤时长 duration_s 必须为正数"; return false; }
    out.duration_s = dur;

    const Value* lv = v.find("left");
    const Value* rv = v.find("right");
    // 兼容扁平写法 left_T / L_T / T_left 等
    BoundarySpec lb, rb;
    if (lv) {
        if (!boundaryFromValue(*lv, lb, err)) return false;
    } else {
        BoundarySpec b;
        double Tl = v.numAny({"left_T_c", "left_T", "T_left", "Tleft", "L_T", "TL",
                             "left_temp", "T_l", "T_L"}, 0.0);
        bool loff = v.boolAny({"left_off", "left_adiabatic", "left_power_off", "L_off"}, false);
        if (loff) { b.kind = BOUNDARY_ADIABATIC; }
        else if (Tl > 0.0) { b.kind = BOUNDARY_TEMP; b.T_c = Tl; }
        else { err = "缺少左板设置（left 或 left_T_c/left_off）"; return false; }
        lb = b;
    }
    if (rv) {
        if (!boundaryFromValue(*rv, rb, err)) return false;
    } else {
        BoundarySpec b;
        double Tr = v.numAny({"right_T_c", "right_T", "T_right", "Tright", "R_T", "TR",
                             "right_temp", "T_r", "T_R"}, 0.0);
        bool roff = v.boolAny({"right_off", "right_adiabatic", "right_power_off", "R_off"}, false);
        if (roff) { b.kind = BOUNDARY_ADIABATIC; }
        else if (Tr > 0.0) { b.kind = BOUNDARY_TEMP; b.T_c = Tr; }
        else { err = "缺少右板设置（right 或 right_T_c/right_off）"; return false; }
        rb = b;
    }
    out.left = lb;
    out.right = rb;
    return true;
}

std::string boundaryJson(const BoundarySpec& b) {
    if (b.kind == BOUNDARY_ADIABATIC)
        return "{\"mode\":\"adiabatic\",\"kind\":1,\"T_c\":0}";
    return "{\"mode\":\"temp\",\"kind\":0,\"T_c\":" + jnum(b.T_c) + "}";
}

std::string gridReportJson(const GridReport& r) {
    std::string o = "{";
    o += "\"dx_mm\":" + jnum(r.dx_mm);
    o += ",\"dt_s\":" + jnum(r.dt_s);
    o += ",\"cell_count\":" + std::to_string(r.cell_count);
    o += ",\"substeps\":" + std::to_string(r.substeps);
    o += ",\"sim_time_s\":" + jnum(r.sim_time_s);
    o += ",\"cumulative_time_s\":" + jnum(r.cumulative_time_s);
    o += ",\"core_thickness_mm\":" + jnum(r.core_thickness_mm);
    o += ",\"core_locked_mm\":" + jnum(r.core_locked_mm);
    o += ",\"core_zero_nodes\":" + std::to_string(r.core_zero_nodes);
    o += ",\"energy_depth_mm\":" + jnum(r.energy_depth_mm);
    o += ",\"equilibrium_core_mm\":" + jnum(r.equilibrium_core_mm);
    o += ",\"equilibrium_mean_temp_c\":" + jnum(r.equilibrium_mean_temp_c);
    o += ",\"penetrated\":" + std::string(r.penetrated ? "true" : "false");
    o += ",\"penetration_within_s\":" + jnumOrNull(r.penetration_within_s);
    o += ",\"penetration_time_s\":" + jnumOrNull(r.penetration_time_s);
    o += ",\"verdict\":\"" + std::string(verdictCodeName(r.verdict)) + "\"";
    o += ",\"verdict_zh\":\"" + std::string(verdictCodeZh(r.verdict)) + "\"";
    o += "}";
    return o;
}

std::string stepResultJson(const StepResult& s) {
    std::string o = "{";
    o += "\"index\":" + std::to_string(s.index);
    o += ",\"cumulative_time_s\":" + jnum(s.cumulative_time_s);
    o += ",\"verdict\":\"" + std::string(verdictCodeName(s.verdict)) + "\"";
    o += ",\"verdict_zh\":\"" + std::string(verdictCodeZh(s.verdict)) + "\"";
    o += ",\"penetration_time_s\":" + jnumOrNull(s.penetration_time_s);
    o += ",\"coarse\":" + gridReportJson(s.coarse);
    o += ",\"fine\":" + gridReportJson(s.fine);
    o += "}";
    return o;
}

std::string gridStateJson(const GridState& g) {
    std::string o = "{";
    o += "\"dx_mm\":" + jnum(g.dx_mm);
    o += ",\"dt_s\":" + jnum(g.dt_s);
    o += ",\"cell_count\":" + std::to_string(g.cell_count);
    o += ",\"sim_clock_s\":" + jnum(g.sim_clock_s);
    o += ",\"h\":[";
    for (size_t i = 0; i < g.h.size(); ++i) {
        if (i) o.push_back(',');
        o += jnum(g.h[i]);
    }
    o += "]}";
    return o;
}

void ensureParentDir(const std::string& path) {
    size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || slash == 0) return;
    std::string dir = path.substr(0, slash);
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/') mkdir(cur.c_str(), 0755);
    }
    mkdir(dir.c_str(), 0755);
}

// 进程级互斥（同机多 CLI 并发时配合文件锁）
std::mutex& cliMutex() { static std::mutex m; return m; }

} // namespace

// ---------------- 判定码 ----------------

const char* verdictCodeName(int code) {
    switch (code) {
        case VERDICT_CORE_KEPT:              return "core_kept";
        case VERDICT_RESIDUAL_WILL_BREAK:    return "residual_will_break";
        case VERDICT_PENETRATED:             return "penetrated";
    }
    return "unknown";
}
const char* verdictCodeZh(int code) {
    switch (code) {
        case VERDICT_CORE_KEPT:              return "留芯";
        case VERDICT_RESIDUAL_WILL_BREAK:    return "余热将穿";
        case VERDICT_PENETRATED:             return "已融穿";
    }
    return "未知";
}

// ---------------- 校验 ----------------

std::string validateOrderConfig(const OrderConfig& cfg) {
    if (!(cfg.thickness_mm > 0.0)) return "砖厚 thickness_mm 必须为正";
    if (!(cfg.dx_coarse_mm > 0.0) || !(cfg.dx_fine_mm > 0.0))
        return "两档网格分辨率必须为正";
    if (!(cfg.dx_fine_mm < cfg.dx_coarse_mm))
        return "细档分辨率 dx_fine 应小于粗档 dx_coarse（数值更小）";
    if (cfg.dx_coarse_mm > cfg.thickness_mm)
        return "网格分辨率不得大于砖厚";
    if (!(cfg.fo_number > 0.0 && cfg.fo_number < 0.5))
        return "显式傅里叶数 fo_number 须位于 (0, 0.5)";
    if (!(cfg.mat.alpha > 0.0 && cfg.mat.c > 0.0 && cfg.mat.L > 0.0))
        return "物性参数 alpha/c/L 必须为正";
    // 规模护栏：细档节点数与单步子步数上限，防止误填导致 OOM/超时
    long nFine = std::lround(cfg.thickness_mm / cfg.dx_fine_mm) + 1;
    if (nFine > 200000) return "细档节点数超过 200000，请放大 dx_fine";
    double dtF = cfg.fo_number * cfg.dx_fine_mm * cfg.dx_fine_mm / cfg.mat.alpha;
    if (!(dtF > 0.0)) return "细档时间步长无效";
    (void)dtF;
    return "";
}

std::string validateStepSpec(const StepSpec& step, const OrderConfig& cfg) {
    if (!(step.duration_s > 0.0)) return "步骤时长必须为正";
    if (step.duration_s > 1.0e5) return "单步时长超出上限 100000 s";
    for (const BoundarySpec* b : {&step.left, &step.right}) {
        if (b->kind == BOUNDARY_TEMP) {
            if (!(b->T_c > 0.0)) return "正温板温必须 > 0 ℃";
            if (!(b->T_c <= 2000.0)) return "板温超出上限 2000 ℃";
        } else if (b->kind != BOUNDARY_ADIABATIC) {
            return "边界模式无效";
        }
    }
    if (validateOrderConfig(cfg).empty()) {
        double dtF = cfg.fo_number * cfg.dx_fine_mm * cfg.dx_fine_mm / cfg.mat.alpha;
        long maxSub = std::lround(std::ceil(step.duration_s / dtF));
        if (maxSub > 20000000) return "单步细档子步数超过 2e7，请缩短时长或放大细网格";
    }
    return "";
}

std::string validateRollback(const Order& order, int toStep) {
    if (toStep < 0 || toStep > order.current_step)
        return "回退目标步无效：须为 0（初态）到当前步 " +
               std::to_string(order.current_step) + " 之间的整数";
    return "";
}

// ---------------- 核心求解 ----------------

GridReport advanceGrid(GridState& state, const OrderConfig& cfg,
                       const StepSpec& step, bool fineGrid,
                       double cumBeforeNominal) {
    const double dx = state.dx_mm;
    (void)fineGrid; // 档别由 state.dx_mm 决定，参数保留用于调用方语义
    const double r = cfg.fo_number;
    const double alpha = cfg.mat.alpha;
    const double c = cfg.mat.c;
    const double Lm = cfg.mat.L;
    const double dt = r * dx * dx / alpha;
    const long ns = std::lround(std::ceil(step.duration_s / dt));
    const int N = state.cell_count;

    // 以配置重算/核对状态（state 由 makeInitialState 建立，dt 一致）
    state.dt_s = dt;

    std::vector<double> T(N, 0.0);
    double* __restrict h = state.h.data();
    double* __restrict Tp = T.data();
    const double invC = 1.0 / c;
    const double rc = r * c;

    GridReport rep;
    rep.dx_mm = dx;
    rep.dt_s = dt;
    rep.cell_count = N;
    rep.substeps = ns;
    rep.sim_time_s = static_cast<double>(ns) * dt;
    rep.cumulative_time_s = cumBeforeNominal + step.duration_s;

    // 融穿事件检测：热循环保持纯向量化，芯厚按固定子步间隔采样，
    // 再在相邻采样点间线性插值零穿越（采样间隔 K*dt ≈ 0.005s，远小于 ±0.15s 容差）。
    constexpr long EVENT_SAMPLE_K = 64;
    double sampleCore = coreMetric(state.h, dx, Lm);
    double sampleT = 0.0;
    double eventWithin = -1.0;
    bool found = false;
    auto noteSample = [&](double coreNow, double tNow) {
        if (!found && sampleCore > 0.0 && coreNow <= 0.0) {
            double frac = sampleCore / (sampleCore - coreNow);
            frac = clamp01(frac);
            eventWithin = sampleT + frac * (tNow - sampleT);
            found = true;
        }
        sampleCore = coreNow;
        sampleT = tNow;
    };
    noteSample(sampleCore, 0.0); // S0（不会触发穿越）

    for (long n = 0; n < ns; ++n) {
        // 焓→温（无分支恒等式 min(0,h/c)+max(0,(h-L)/c)，可向量化）
        for (int i = 0; i < N; ++i)
            Tp[i] = temperatureFast(h[i], invC, Lm);

        // 左板节点 0：虚节点法（与原求解器同一约定）
        if (step.left.kind == BOUNDARY_TEMP) {
            const double Tw = step.left.T_c;
            const double ghost = 2.0 * Tw - Tp[0];
            h[0] += rc * (Tp[1] - 2.0 * Tp[0] + ghost);
        } else {
            h[0] += rc * (Tp[1] - Tp[0]);
        }
        // 内部节点 FTCS
        for (int i = 1; i < N - 1; ++i) {
            h[i] += rc * (Tp[i - 1] - 2.0 * Tp[i] + Tp[i + 1]);
        }
        // 右板节点 N-1
        if (step.right.kind == BOUNDARY_TEMP) {
            const double Tw = step.right.T_c;
            const double ghost = 2.0 * Tw - Tp[N - 1];
            h[N - 1] += rc * (Tp[N - 2] - 2.0 * Tp[N - 1] + ghost);
        } else {
            h[N - 1] += rc * (Tp[N - 2] - Tp[N - 1]);
        }

        if (((n + 1) % EVENT_SAMPLE_K) == 0 && n + 1 < ns)
            noteSample(coreMetric(state.h, dx, Lm),
                       static_cast<double>(n + 1) * dt);
    }

    // 步末统计
    long zeroNodes = 0;
    double lockedMm = 0.0;
    lockedCoreStats(state.h, dx, zeroNodes, lockedMm);
    double finalCore = coreMetric(state.h, dx, Lm);
    noteSample(finalCore, rep.sim_time_s); // 末采样点（含最后一段）

    double totalH = 0.0;
    for (int i = 0; i < N; ++i) totalH += h[i];
    const double eDepth = totalH * dx / Lm; // 能量当量融深（原口径）

    rep.core_thickness_mm = std::max(0.0, finalCore);
    rep.core_locked_mm = lockedMm;
    rep.core_zero_nodes = zeroNodes;
    rep.energy_depth_mm = eDepth;

    if (eDepth >= cfg.thickness_mm) {
        rep.equilibrium_core_mm = 0.0;
        rep.equilibrium_mean_temp_c =
            Lm * (eDepth - cfg.thickness_mm) / (c * cfg.thickness_mm);
    } else {
        rep.equilibrium_core_mm = cfg.thickness_mm - eDepth;
        rep.equilibrium_mean_temp_c = 0.0;
    }

    rep.penetrated = found;
    rep.penetration_within_s = found ? eventWithin : -1.0;
    rep.penetration_time_s = found ? cumBeforeNominal + eventWithin : -1.0;

    if (found) rep.verdict = VERDICT_PENETRATED;
    else if (eDepth >= cfg.thickness_mm) rep.verdict = VERDICT_RESIDUAL_WILL_BREAK;
    else rep.verdict = VERDICT_CORE_KEPT;

    state.sim_clock_s += rep.sim_time_s;
    return rep;
}

// ---------------- 工单状态机 ----------------

StepResult previewStep(const Order& order, const StepSpec& step) {
    StepResult res;
    res.index = order.current_step + 1;
    res.cumulative_time_s = order.checkpoints.back().cumulative_s + step.duration_s;

    GridState gc = order.checkpoints.back().coarse;
    GridState gf = order.checkpoints.back().fine;
    res.coarse = advanceGrid(gc, order.config, step, false,
                             order.checkpoints.back().cumulative_s);
    res.fine = advanceGrid(gf, order.config, step, true,
                           order.checkpoints.back().cumulative_s);
    res.verdict = res.fine.verdict;
    res.penetration_time_s = res.fine.penetration_time_s;
    return res;
}

std::string commitStep(Order& order, const StepSpec& step,
                       const std::string& nowIso) {
    if (order.status == "sealed")
        return "工单已融穿封单，禁止推进；请回退到未穿历史步后重开";
    std::string err = validateStepSpec(step, order.config);
    if (!err.empty()) return err;
    if (order.checkpoints.empty()) return "工单缺少初态检查点";

    const double cumBefore = order.checkpoints.back().cumulative_s;
    GridState gc = order.checkpoints.back().coarse;
    GridState gf = order.checkpoints.back().fine;

    GridReport rc = advanceGrid(gc, order.config, step, false, cumBefore);
    GridReport rf = advanceGrid(gf, order.config, step, true, cumBefore);

    StepRecord rec;
    rec.index = order.current_step + 1;
    rec.left = step.left;
    rec.right = step.right;
    rec.duration_s = step.duration_s;
    rec.cum_start_s = cumBefore;
    rec.cum_end_s = cumBefore + step.duration_s;
    rec.result.index = rec.index;
    rec.result.cumulative_time_s = rec.cum_end_s;
    rec.result.coarse = rc;
    rec.result.fine = rf;
    rec.result.verdict = rf.verdict;
    rec.result.penetration_time_s = rf.penetration_time_s;

    Checkpoint cp;
    cp.step = rec.index;
    cp.cumulative_s = rec.cum_end_s;
    cp.coarse = std::move(gc);
    cp.fine = std::move(gf);

    order.steps.push_back(std::move(rec));
    order.checkpoints.push_back(std::move(cp));
    order.current_step = rec.index;
    order.updated_at = nowIso;
    if (rf.verdict == VERDICT_PENETRATED) {
        order.status = "sealed";
        order.sealed_at_s = rf.penetration_time_s;
    }
    return "";
}

std::string commitSteps(Order& order, const std::vector<StepSpec>& steps,
                        const std::string& nowIso,
                        std::vector<StepResult>* outResults) {
    for (const auto& s : steps) {
        std::string err = commitStep(order, s, nowIso);
        if (!err.empty()) return err;
        if (outResults) outResults->push_back(order.steps.back().result);
        if (order.status == "sealed") break; // 融穿即封单，后续步不再执行
    }
    return "";
}

std::string rollbackOrder(Order& order, int toStep, const std::string& nowIso) {
    std::string err = validateRollback(order, toStep);
    if (!err.empty()) return err;
    if (toStep < static_cast<int>(order.steps.size()))
        order.steps.resize(toStep);
    order.checkpoints.resize(static_cast<size_t>(toStep) + 1);
    order.current_step = toStep;
    order.status = "active"; // 回退到未穿步即重开（若回退点之前曾封单也同样解封）
    order.sealed_at_s = -1.0;
    order.updated_at = nowIso;
    return "";
}

// ---------------- JSON 持久化 ----------------

std::string orderToJson(const Order& o) {
    std::string s;
    s += "{\n";
    s += "  \"schema\":" + jstr(o.schema) + ",\n";
    s += "  \"id\":" + jstr(o.id) + ",\n";
    s += "  \"title\":" + jstr(o.title) + ",\n";
    s += "  \"created_at\":" + jstr(o.created_at) + ",\n";
    s += "  \"updated_at\":" + jstr(o.updated_at) + ",\n";
    s += "  \"config\":{";
    s += "\"thickness_mm\":" + jnum(o.config.thickness_mm);
    s += ",\"dx_coarse_mm\":" + jnum(o.config.dx_coarse_mm);
    s += ",\"dx_fine_mm\":" + jnum(o.config.dx_fine_mm);
    s += ",\"fo_number\":" + jnum(o.config.fo_number);
    s += ",\"alpha\":" + jnum(o.config.mat.alpha);
    s += ",\"c\":" + jnum(o.config.mat.c);
    s += ",\"latent\":" + jnum(o.config.mat.L);
    s += "},\n";
    s += "  \"status\":" + jstr(o.status) + ",\n";
    s += "  \"current_step\":" + std::to_string(o.current_step) + ",\n";
    s += "  \"sealed_at_s\":" + jnumOrNull(o.sealed_at_s) + ",\n";

    s += "  \"steps\":[";
    for (size_t i = 0; i < o.steps.size(); ++i) {
        const StepRecord& r = o.steps[i];
        if (i) s += ",";
        s += "\n    {\"index\":" + std::to_string(r.index);
        s += ",\"left\":" + boundaryJson(r.left);
        s += ",\"right\":" + boundaryJson(r.right);
        s += ",\"duration_s\":" + jnum(r.duration_s);
        s += ",\"cumulative_start_s\":" + jnum(r.cum_start_s);
        s += ",\"cumulative_end_s\":" + jnum(r.cum_end_s);
        s += ",\"result\":" + stepResultJson(r.result);
        s += "}";
    }
    if (!o.steps.empty()) s += "\n  ";
    s += "],\n";

    s += "  \"checkpoints\":[";
    for (size_t i = 0; i < o.checkpoints.size(); ++i) {
        const Checkpoint& cp = o.checkpoints[i];
        if (i) s += ",";
        s += "\n    {\"step\":" + std::to_string(cp.step);
        s += ",\"cumulative_s\":" + jnum(cp.cumulative_s);
        s += ",\"coarse\":" + gridStateJson(cp.coarse);
        s += ",\"fine\":" + gridStateJson(cp.fine);
        s += "}";
    }
    if (!o.checkpoints.empty()) s += "\n  ";
    s += "]\n}\n";
    return s;
}

namespace {

BoundarySpec boundaryFromJsonValue(const Value& v) {
    BoundarySpec b;
    std::string mode = v.strAny({"mode", "type"}, "");
    for (char& ch : mode) ch = static_cast<char>(std::tolower((unsigned char)ch));
    int kind = static_cast<int>(v.numAny({"kind"}, -1.0));
    bool off = v.boolAny({"adiabatic", "off"}, false);
    if (off || mode == "adiabatic" || mode == "off" || mode == "power_off" ||
        kind == BOUNDARY_ADIABATIC) {
        b.kind = BOUNDARY_ADIABATIC;
    } else {
        b.kind = BOUNDARY_TEMP;
        b.T_c = v.numAny({"T_c", "T"}, 0.0);
    }
    return b;
}

GridReport gridReportFromJson(const Value& v) {
    GridReport r;
    r.dx_mm = v.numAny({"dx_mm", "dx"}, 0.0);
    r.dt_s = v.numAny({"dt_s", "time_step_s"}, 0.0);
    r.cell_count = static_cast<int>(v.numAny({"cell_count", "cells"}, 0.0));
    r.substeps = static_cast<long>(v.numAny({"substeps", "steps"}, 0.0));
    r.sim_time_s = v.numAny({"sim_time_s"}, 0.0);
    r.cumulative_time_s = v.numAny({"cumulative_time_s", "cumulative_s"}, 0.0);
    r.core_thickness_mm = v.numAny({"core_thickness_mm", "core_mm"}, 0.0);
    r.core_locked_mm = v.numAny({"core_locked_mm"}, 0.0);
    r.core_zero_nodes = static_cast<long>(v.numAny({"core_zero_nodes"}, 0.0));
    r.energy_depth_mm = v.numAny({"energy_depth_mm"}, 0.0);
    r.equilibrium_core_mm = v.numAny({"equilibrium_core_mm", "final_core_mm"}, 0.0);
    r.equilibrium_mean_temp_c =
        v.numAny({"equilibrium_mean_temp_c", "mean_temp_c"}, 0.0);
    r.penetrated = v.boolAny({"penetrated"}, false);
    r.penetration_within_s = v.numAny({"penetration_within_s"}, -1.0);
    r.penetration_time_s = v.numAny({"penetration_time_s"}, -1.0);
    std::string verd = v.strAny({"verdict"}, "core_kept");
    if (verd == "penetrated" || verd == "已融穿") r.verdict = VERDICT_PENETRATED;
    else if (verd == "residual_will_break" || verd == "余热将穿")
        r.verdict = VERDICT_RESIDUAL_WILL_BREAK;
    else r.verdict = VERDICT_CORE_KEPT;
    return r;
}

GridState gridStateFromJson(const Value& v) {
    GridState g;
    g.dx_mm = v.numAny({"dx_mm"}, 0.0);
    g.dt_s = v.numAny({"dt_s"}, 0.0);
    g.cell_count = static_cast<int>(v.numAny({"cell_count"}, 0.0));
    g.sim_clock_s = v.numAny({"sim_clock_s"}, 0.0);
    const Value* hv = v.find("h");
    if (hv && hv->type == Value::Arr) {
        g.h.reserve(hv->arr.size());
        for (const Value& x : hv->arr)
            g.h.push_back(x.type == Value::Num ? x.num : 0.0);
    }
    if (g.cell_count == 0) g.cell_count = static_cast<int>(g.h.size());
    return g;
}

StepResult stepResultFromJson(const Value& v) {
    StepResult r;
    r.index = static_cast<int>(v.numAny({"index"}, 0.0));
    r.cumulative_time_s = v.numAny({"cumulative_time_s"}, 0.0);
    r.penetration_time_s = v.numAny({"penetration_time_s"}, -1.0);
    if (const Value* c = v.find("coarse")) r.coarse = gridReportFromJson(*c);
    if (const Value* f = v.find("fine")) r.fine = gridReportFromJson(*f);
    r.verdict = r.fine.verdict;
    return r;
}

} // namespace

bool orderFromJson(const std::string& text, Order& o, std::string& err) {
    Value root;
    if (!meltjson::parse(text, root, err)) return false;
    if (root.type != Value::Obj) { err = "状态文件根须为对象"; return false; }

    o = Order();
    o.schema = root.strOr("schema", "melt-work-order/1");
    o.id = root.strOr("id", "");
    o.title = root.strOr("title", "");
    o.created_at = root.strOr("created_at", "");
    o.updated_at = root.strOr("updated_at", "");
    o.status = root.strOr("status", "active");
    o.current_step = static_cast<int>(root.numOr("current_step", 0.0));
    o.sealed_at_s = root.numOr("sealed_at_s", -1.0);

    if (const Value* cfg = root.find("config")) {
        o.config.thickness_mm = cfg->numAny({"thickness_mm", "thickness", "H"}, 6.0);
        o.config.dx_coarse_mm = cfg->numAny({"dx_coarse_mm", "dx_coarse", "dxCoarse"}, 0.05);
        o.config.dx_fine_mm = cfg->numAny({"dx_fine_mm", "dx_fine", "dxFine"}, 0.005);
        o.config.fo_number = cfg->numAny({"fo_number", "fo", "r"}, 0.45);
        o.config.mat.alpha = cfg->numAny({"alpha"}, 0.14);
        o.config.mat.c = cfg->numAny({"c"}, 4.2);
        o.config.mat.L = cfg->numAny({"latent", "L"}, 334.0);
    }

    if (const Value* steps = root.find("steps"); steps && steps->type == Value::Arr) {
        for (const Value& sv : steps->arr) {
            StepRecord rec;
            rec.index = static_cast<int>(sv.numOr("index", 0.0));
            if (const Value* l = sv.find("left")) rec.left = boundaryFromJsonValue(*l);
            if (const Value* r = sv.find("right")) rec.right = boundaryFromJsonValue(*r);
            rec.duration_s = sv.numOr("duration_s", 0.0);
            rec.cum_start_s = sv.numOr("cumulative_start_s", 0.0);
            rec.cum_end_s = sv.numOr("cumulative_end_s", 0.0);
            if (const Value* res = sv.find("result")) rec.result = stepResultFromJson(*res);
            o.steps.push_back(std::move(rec));
        }
    }
    if (const Value* cps = root.find("checkpoints"); cps && cps->type == Value::Arr) {
        for (const Value& cv : cps->arr) {
            Checkpoint cp;
            cp.step = static_cast<int>(cv.numOr("step", 0.0));
            cp.cumulative_s = cv.numOr("cumulative_s", 0.0);
            if (const Value* c = cv.find("coarse")) cp.coarse = gridStateFromJson(*c);
            if (const Value* f = cv.find("fine")) cp.fine = gridStateFromJson(*f);
            o.checkpoints.push_back(std::move(cp));
        }
    }
    return true;
}

// ---------------- ID / 时间 ----------------

std::string nowIsoUtc() {
    std::time_t t = std::time(nullptr);
    std::tm tmv{};
#if defined(_WIN32)
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    return std::string(buf);
}

std::string newOrderId() {
    static std::mt19937_64 rng(
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
        static_cast<uint64_t>(getpid()));
    std::uniform_int_distribution<unsigned> dist(0, 0xFFFF);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "ord-%lld-%04x%04x",
                  static_cast<long long>(std::time(nullptr)),
                  dist(rng), dist(rng));
    return buf;
}

namespace {

Order makeNewOrderFromRequest(const Value& req, std::string& err) {
    Order o;
    o.id = req.strAny({"id", "order_id"}, "");
    o.title = req.strAny({"title", "name"}, "冰砖工单");
    o.created_at = nowIsoUtc();
    o.updated_at = o.created_at;
    if (o.id.empty()) o.id = newOrderId();

    const Value* cfgV = req.find("config");
    const Value& cfg = cfgV ? *cfgV : req; // 允许顶层直接给厚度/网格
    o.config.thickness_mm = cfg.numAny({"thickness_mm", "thickness", "H", "brick_thickness_mm"}, 6.0);
    o.config.dx_coarse_mm = cfg.numAny({"dx_coarse_mm", "dx_coarse", "dxCoarse", "dx_coarse_mm"}, 0.05);
    o.config.dx_fine_mm = cfg.numAny({"dx_fine_mm", "dx_fine", "dxFine", "dx_fine_mm"}, 0.005);
    o.config.fo_number = cfg.numAny({"fo_number", "fo", "r"}, 0.45);
    o.config.mat.alpha = cfg.numAny({"alpha", "alpha_mm2_s"}, 0.14);
    o.config.mat.c = cfg.numAny({"c", "c_jgK"}, 4.2);
    o.config.mat.L = cfg.numAny({"latent", "L", "L_jg"}, 334.0);

    err = validateOrderConfig(o.config);
    if (!err.empty()) return o;

    Checkpoint init;
    init.step = 0;
    init.cumulative_s = 0.0;
    init.coarse = makeInitialState(o.config, false);
    init.fine = makeInitialState(o.config, true);
    o.checkpoints.push_back(std::move(init));
    o.status = "active";
    o.current_step = 0;
    return o;
}

bool readRequestJson(const std::string& requestArg,
                     const std::string& requestFile, bool fromStdin,
                     Value& out, std::string& err) {
    std::string text;
    if (!requestArg.empty()) {
        text = requestArg;
    } else if (!requestFile.empty()) {
        std::ifstream fh(requestFile, std::ios::binary);
        if (!fh) { err = "无法读取请求文件：" + requestFile; return false; }
        std::ostringstream ss; ss << fh.rdbuf(); text = ss.str();
    } else if (fromStdin) {
        std::ostringstream ss; ss << std::cin.rdbuf(); text = ss.str();
    } else {
        text = "{}";
    }
    if (text.empty()) text = "{}";
    return meltjson::parse(text, out, err);
}

void printEnvelope(const std::string& body) {
    std::fputs(body.c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

int writeStateAtomic(const std::string& path, const Order& o) {
    ensureParentDir(path);
    std::string tmp = path + ".tmp";
    {
        std::ofstream fh(tmp, std::ios::binary | std::ios::trunc);
        if (!fh) return 0;
        std::string json = orderToJson(o);
        fh.write(json.data(), static_cast<std::streamsize>(json.size()));
        if (!fh) return 0;
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        return 0;
    }
    return 1;
}

// 文件锁：同 state 的并发 CLI 调用串行化
struct FileLock {
    int fd = -1;
    explicit FileLock(const std::string& path) {
        std::string lockPath = path + ".lock";
        ensureParentDir(lockPath);
        fd = ::open(lockPath.c_str(), O_CREAT | O_RDWR, 0644);
        if (fd >= 0) ::flock(fd, LOCK_EX);
    }
    ~FileLock() { if (fd >= 0) { ::flock(fd, LOCK_UN); ::close(fd); } }
};

std::string parseRollbackTarget(const Value& req, int current) {
    if (const Value* v = req.find("to_step")) {
        if (v->type == Value::Num) return std::to_string(static_cast<int>(v->num));
    }
    for (const char* key : {"to", "step", "target", "toStep", "history_step"}) {
        const Value* v = req.find(key);
        if (!v) continue;
        if (v->type == Value::Num) return std::to_string(static_cast<int>(v->num));
        if (v->type == Value::Str) {
            std::string s = v->str;
            for (char& ch : s) ch = static_cast<char>(std::tolower((unsigned char)ch));
            if (s == "initial" || s == "init" || s == "start" || s == "zero" || s == "0" ||
                s == "初态" || s == "初始" || s == "初始态") return "0";
            if (s.rfind("step", 0) == 0) {
                std::string num = s.substr(4);
                if (!num.empty()) return num;
            }
            if (s == "first" || s == "首步" || s == "第一步") return "1";
            return s; // 交给校验报错
        }
    }
    return std::to_string(current); // 默认回退到初态？不——默认要求显式；这里给 current 会导致 no-op。
}

} // namespace

// ---------------- CLI ----------------

int orderCliMain(int argc, char** argv) {
    std::lock_guard<std::mutex> glock(cliMutex());

    std::string statePath, action, requestArg, requestFile;
    bool requestStdin = false;
    for (int i = 0; i < argc; ++i) {
        std::string a = argv[i];
        auto takeVal = [&](const std::string& key) -> std::string {
            std::string prefix = "--" + key + "=";
            if (a.rfind(prefix, 0) == 0) return a.substr(prefix.size());
            if (a == "--" + key && i + 1 < argc) return std::string(argv[++i]);
            return "";
        };
        if (a == "selftest" && action.empty()) { action = "selftest"; continue; }
        std::string v;
        if ((v = takeVal("state")) != "") statePath = v;
        else if ((v = takeVal("action")) != "") action = v;
        else if ((v = takeVal("request")) != "") requestArg = v;
        else if ((v = takeVal("request-file")) != "") requestFile = v;
        else if (a == "--request-stdin") requestStdin = true;
    }

    if (action == "selftest") return orderSelftest();

    if (action.empty()) action = "get";
    if (statePath.empty()) {
        printEnvelope("{\"ok\":false,\"error\":\"缺少 --state 状态文件路径\"}");
        return 2;
    }

    Value req;
    std::string err;
    if (!readRequestJson(requestArg, requestFile, requestStdin, req, err)) {
        printEnvelope("{\"ok\":false,\"error\":" + jstr(err) + "}");
        return 2;
    }

    FileLock lock(statePath);

    try {
        if (action == "create") {
            Order o = makeNewOrderFromRequest(req, err);
            if (!err.empty()) {
                printEnvelope("{\"ok\":false,\"error\":" + jstr(err) + "}");
                return 2;
            }
            if (!writeStateAtomic(statePath, o)) {
                printEnvelope("{\"ok\":false,\"error\":\"状态文件写入失败：" +
                              jstr(statePath) + "\"}");
                return 2;
            }
            std::string body = "{\"ok\":true,\"action\":\"create\",\"order\":" +
                               orderToJson(o) + "}";
            printEnvelope(body);
            return 0;
        }

        // 其余动作都需要已有状态
        Order o;
        std::ifstream fh(statePath, std::ios::binary);
        if (!fh) {
            printEnvelope("{\"ok\":false,\"error\":\"状态文件不存在或无法打开：" +
                          jstr(statePath) + "\"}");
            return 2;
        }
        std::ostringstream ss;
        ss << fh.rdbuf();
        std::string text = ss.str();
        if (!orderFromJson(text, o, err)) {
            printEnvelope("{\"ok\":false,\"error\":\"状态文件解析失败：" + jstr(err) + "\"}");
            return 2;
        }

        if (action == "get") {
            printEnvelope("{\"ok\":true,\"action\":\"get\",\"order\":" + orderToJson(o) + "}");
            return 0;
        }

        if (action == "preview") {
            StepSpec step;
            const Value* sv = req.find("step");
            Value stepV = sv ? *sv : req;
            if (!stepFromValue(stepV, step, err)) {
                printEnvelope("{\"ok\":false,\"error\":" + jstr(err) + "}");
                return 2;
            }
            err = validateStepSpec(step, o.config);
            if (!err.empty()) {
                printEnvelope("{\"ok\":false,\"error\":" + jstr(err) + "}");
                return 2;
            }
            StepResult res = previewStep(o, step);
            printEnvelope("{\"ok\":true,\"action\":\"preview\",\"result\":" +
                          stepResultJson(res) + ",\"order\":" + orderToJson(o) + "}");
            return 0;
        }

        if (action == "advance") {
            StepSpec step;
            const Value* sv = req.find("step");
            Value stepV = sv ? *sv : req;
            if (!stepFromValue(stepV, step, err)) {
                printEnvelope("{\"ok\":false,\"error\":" + jstr(err) + "}");
                return 2;
            }
            std::string now = nowIsoUtc();
            // 先在副本上提交校验/计算？commitStep 直接改 o；失败时它在封单/校验
            // 阶段返回且不修改（封单检查与校验都在任何修改之前）。
            err = commitStep(o, step, now);
            if (!err.empty()) {
                printEnvelope("{\"ok\":false,\"error\":" + jstr(err) +
                              ",\"order\":" + orderToJson(o) + "}");
                return 2;
            }
            if (!writeStateAtomic(statePath, o)) {
                printEnvelope("{\"ok\":false,\"error\":\"状态文件写入失败，现态未确认\"}");
                return 2;
            }
            printEnvelope("{\"ok\":true,\"action\":\"advance\",\"result\":" +
                          stepResultJson(o.steps.back().result) +
                          ",\"order\":" + orderToJson(o) + "}");
            return 0;
        }

        if (action == "rollback") {
            std::string targetStr = parseRollbackTarget(req, o.current_step);
            int to = std::atoi(targetStr.c_str());
            err = rollbackOrder(o, to, nowIsoUtc());
            if (!err.empty()) {
                printEnvelope("{\"ok\":false,\"error\":" + jstr(err) +
                              ",\"order\":" + orderToJson(o) + "}");
                return 2;
            }
            if (!writeStateAtomic(statePath, o)) {
                printEnvelope("{\"ok\":false,\"error\":\"回退后状态写入失败\"}");
                return 2;
            }
            printEnvelope("{\"ok\":true,\"action\":\"rollback\",\"to_step\":" +
                          std::to_string(to) + ",\"order\":" + orderToJson(o) + "}");
            return 0;
        }

        if (action == "run" || action == "run-all" || action == "bulk") {
            std::vector<StepSpec> specs;
            const Value* arr = req.find("steps");
            if (!arr || arr->type != Value::Arr || arr->arr.empty()) {
                printEnvelope("{\"ok\":false,\"error\":\"run 动作需要非空 steps 数组\"}");
                return 2;
            }
            for (const Value& sv : arr->arr) {
                StepSpec sp;
                if (!stepFromValue(sv, sp, err)) {
                    printEnvelope("{\"ok\":false,\"error\":" + jstr(err) + "}");
                    return 2;
                }
                err = validateStepSpec(sp, o.config);
                if (!err.empty()) {
                    printEnvelope("{\"ok\":false,\"error\":" + jstr(err) + "}");
                    return 2;
                }
                specs.push_back(sp);
            }
            std::vector<StepResult> results;
            err = commitSteps(o, specs, nowIsoUtc(), &results);
            if (!err.empty()) {
                // 批量中某步失败：不写盘，现态保持
                printEnvelope("{\"ok\":false,\"error\":" + jstr(err) + "}");
                return 2;
            }
            if (!writeStateAtomic(statePath, o)) {
                printEnvelope("{\"ok\":false,\"error\":\"批量结果写入失败\"}");
                return 2;
            }
            std::string rb = "{\"ok\":true,\"action\":\"run\",\"results\":[";
            for (size_t i = 0; i < results.size(); ++i) {
                if (i) rb += ",";
                rb += stepResultJson(results[i]);
            }
            rb += "],\"order\":" + orderToJson(o) + "}";
            printEnvelope(rb);
            return 0;
        }

        printEnvelope("{\"ok\":false,\"error\":\"未知 action：" + jstr(action) +
                      "（支持 create/get/preview/advance/rollback/run/selftest）\"}");
        return 2;
    } catch (const std::exception& e) {
        printEnvelope("{\"ok\":false,\"error\":\"内部异常：" + jstr(e.what()) + "\"}");
        return 2;
    }
}

// ---------------- 内置验收剧本 ----------------

int orderSelftest() {
    auto ok = [](bool cond, const std::string& msg) {
        std::printf("  [%s] %s\n", cond ? "PASS" : "FAIL", msg.c_str());
        return cond ? 0 : 1;
    };
    int fails = 0;
    auto tStart = std::chrono::steady_clock::now();

    OrderConfig cfg; // 6mm / 0.05 / 0.005 / 原物性
    Order o;
    o.id = "selftest"; o.title = "selftest";
    o.created_at = o.updated_at = nowIsoUtc();
    o.config = cfg;
    Checkpoint init; init.step = 0;
    init.coarse = makeInitialState(cfg, false);
    init.fine = makeInitialState(cfg, true);
    o.checkpoints.push_back(std::move(init));

    // 首步：左90 右60 30s
    StepSpec s1; s1.left.kind = BOUNDARY_TEMP; s1.left.T_c = 90;
    s1.right.kind = BOUNDARY_TEMP; s1.right.T_c = 60; s1.duration_s = 30;
    std::string err = commitStep(o, s1, nowIsoUtc());
    if (!err.empty()) { std::printf("selftest commit1 error: %s\n", err.c_str()); return 2; }
    const GridReport& a = o.steps.back().result.fine;
    const double aCore = a.core_thickness_mm;
    const double aEqCore = a.equilibrium_core_mm;
    const double aT = a.equilibrium_mean_temp_c;
    const int aVerdict = a.verdict;
    std::printf("A fine: core_end=%.4f (want 1.06±0.02) eqCore=%.4f (want 0) eqT=%.4f (want 15.30±0.05) verdict=%s\n",
                aCore, aEqCore, aT, verdictCodeZh(aVerdict));
    fails += ok(std::fabs(aCore - 1.06) <= 0.02, "A 步末冰芯厚 1.06±0.02");
    fails += ok(aEqCore == 0.0, "A 终态冰芯厚 0mm");
    fails += ok(std::fabs(aT - 15.30) <= 0.05, "A 终态均温 15.30±0.05℃");
    fails += ok(aVerdict == VERDICT_RESIDUAL_WILL_BREAK, "A 细档判定 余热将穿");

    // 次步：双侧断电绝热 50s
    StepSpec s2; s2.left.kind = BOUNDARY_ADIABATIC; s2.right.kind = BOUNDARY_ADIABATIC;
    s2.duration_s = 50;
    err = commitStep(o, s2, nowIsoUtc());
    if (!err.empty()) { std::printf("selftest commit2 error: %s\n", err.c_str()); return 2; }
    const GridReport& b = o.steps.back().result.fine;
    const bool bPen = b.penetrated;
    const double bPenTime = b.penetration_time_s;
    std::printf("B fine: penetrated=%d penCum=%.4f (want 47.84±0.15) status=%s sealedAt=%.4f\n",
                bPen, bPenTime, o.status.c_str(), o.sealed_at_s);
    fails += ok(bPen, "B 次步内融穿");
    fails += ok(std::fabs(bPenTime - 47.84) <= 0.15, "B 累计融穿时刻 47.84±0.15s");
    fails += ok(o.status == "sealed", "B 融穿封单");
    // 封单后推进必须被拒且现态不变
    size_t stepsBefore = o.steps.size();
    err = commitStep(o, s1, nowIsoUtc());
    fails += ok(!err.empty() && o.steps.size() == stepsBefore && o.status == "sealed",
                "封单后推进被拒收且不改现态");

    // 回退到首步之后（to=1），改双侧 2℃ 推进 25s
    err = rollbackOrder(o, 1, nowIsoUtc());
    fails += ok(err.empty() && o.status == "active" && o.current_step == 1 &&
                    o.steps.size() == 1 && o.checkpoints.size() == 2,
                "回退首步历史点并重开");
    StepSpec s3; s3.left.kind = BOUNDARY_TEMP; s3.left.T_c = 2;
    s3.right.kind = BOUNDARY_TEMP; s3.right.T_c = 2; s3.duration_s = 25;
    err = commitStep(o, s3, nowIsoUtc());
    if (!err.empty()) { std::printf("selftest commit3 error: %s\n", err.c_str()); return 2; }
    const GridReport& c = o.steps.back().result.fine;
    const double cCore = c.core_thickness_mm;
    const double cEqCore = c.equilibrium_core_mm;
    const double cT = c.equilibrium_mean_temp_c;
    const int cVerdict = c.verdict;
    std::printf("C fine: core_end=%.4f (want 0.37±0.02) eqCore=%.4f (want 0.277±0.02) eqT=%.4f (want 0) verdict=%s\n",
                cCore, cEqCore, cT, verdictCodeZh(cVerdict));
    fails += ok(std::fabs(cCore - 0.37) <= 0.02, "C 步末冰芯厚 0.37±0.02");
    fails += ok(std::fabs(cEqCore - 0.277) <= 0.02, "C 终态冰芯厚 0.277±0.02");
    fails += ok(std::fabs(cT) <= 1e-9, "C 终态均温 0℃");
    fails += ok(cVerdict == VERDICT_CORE_KEPT, "C 细档判定 留芯");

    auto tEnd = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(tEnd - tStart).count();
    std::printf("order-selftest elapsed=%.3fs; %s (%d failures)\n",
                elapsed, fails ? "FAILED" : "ALL PASS", fails);

    // JSON 锚点行（供 Docker 自检/外部脚本解析）
    std::printf("{\"selftest\":\"order\",\"ok\":%s,\"elapsed_s\":%.4f,"
                "\"anchors\":{\"A_core_end_mm\":%.5f,\"A_eq_core_mm\":%.5f,"
                "\"A_eq_mean_temp_c\":%.5f,\"B_pen_cum_s\":%.5f,"
                "\"C_core_end_mm\":%.5f,\"C_eq_core_mm\":%.5f,"
                "\"C_eq_mean_temp_c\":%.5f}}\n",
                fails ? "false" : "true", elapsed,
                aCore, aEqCore, aT, bPenTime, cCore, cEqCore, cT);
    return fails ? 1 : 0;
}

} // namespace melt
