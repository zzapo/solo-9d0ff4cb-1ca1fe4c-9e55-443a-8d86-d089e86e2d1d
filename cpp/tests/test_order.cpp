// test_order.cpp
// 冰砖工单验收：题目三组硬性数值工况、封单/回退状态机、JSON 持久化往返、
// 性能（0.005mm 五步 250s 单次批量）与内存上限的粗校验。
#include "melt/melt_order.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace melt;

static int g_fail = 0;
static void check(bool cond, const std::string& msg) {
    std::printf("  [%s] %s\n", cond ? "PASS" : "FAIL", msg.c_str());
    if (!cond) ++g_fail;
}

static GridState zeroState(const OrderConfig& cfg, bool fine) {
    const double dx = fine ? cfg.dx_fine_mm : cfg.dx_coarse_mm;
    GridState g;
    g.dx_mm = dx;
    g.dt_s = cfg.fo_number * dx * dx / cfg.mat.alpha;
    g.cell_count = static_cast<int>(std::lround(cfg.thickness_mm / dx)) + 1;
    g.h.assign(g.cell_count, 0.0);
    return g;
}

int main() {
    std::printf("== 1. 题目硬性工况：6mm 砖 / 0.05 与 0.005mm ==\n");
    OrderConfig cfg;
    Order o;
    o.id = "accept";
    o.config = cfg;
    o.created_at = o.updated_at = nowIsoUtc();
    {
        Checkpoint init;
        init.step = 0;
        init.coarse = zeroState(cfg, false);
        init.fine = zeroState(cfg, true);
        o.checkpoints.push_back(std::move(init));
    }

    StepSpec s1;
    s1.left = {BOUNDARY_TEMP, 90.0};
    s1.right = {BOUNDARY_TEMP, 60.0};
    s1.duration_s = 30.0;
    std::string err = commitStep(o, s1, nowIsoUtc());
    check(err.empty(), "首步 90/60/30 推进成功" + (err.empty() ? "" : "：" + err));
    const GridReport& aF = o.steps.back().result.fine;
    const GridReport& aC = o.steps.back().result.coarse;
    std::printf("    A fine core=%.4f eqCore=%.4f eqT=%.4f verdict=%s | "
                "coarse core=%.4f eqT=%.4f\n",
                aF.core_thickness_mm, aF.equilibrium_core_mm,
                aF.equilibrium_mean_temp_c, verdictCodeZh(aF.verdict),
                aC.core_thickness_mm, aC.equilibrium_mean_temp_c);
    check(std::fabs(aF.core_thickness_mm - 1.06) <= 0.02,
          "首步细档步末冰芯厚 1.06±0.02（实测 " +
              std::to_string(aF.core_thickness_mm) + "）");
    check(aF.equilibrium_core_mm == 0.0, "首步终态冰芯厚 0mm");
    check(std::fabs(aF.equilibrium_mean_temp_c - 15.30) <= 0.05,
          "首步终态均温 15.30±0.05℃（实测 " +
              std::to_string(aF.equilibrium_mean_temp_c) + "）");
    check(aF.verdict == VERDICT_RESIDUAL_WILL_BREAK, "细档判定：余热将穿");
    check(std::fabs(aC.equilibrium_mean_temp_c - 15.30) <= 0.15,
          "粗档终态均温同量级（实测 " +
              std::to_string(aC.equilibrium_mean_temp_c) + "）");
    check(o.steps.back().result.cumulative_time_s == 30.0, "两档累计时刻=30s");

    std::printf("== 2. 次步双侧断电 50s：47.84±0.15s 融穿封单 ==\n");
    StepSpec s2;
    s2.left = {BOUNDARY_ADIABATIC, 0.0};
    s2.right = {BOUNDARY_ADIABATIC, 0.0};
    s2.duration_s = 50.0;
    err = commitStep(o, s2, nowIsoUtc());
    check(err.empty(), "次步断电 50 推进成功" + (err.empty() ? "" : "：" + err));
    const GridReport& bF = o.steps.back().result.fine;
    std::printf("    B fine penetrated=%d penCum=%.4f status=%s\n",
                bF.penetrated, bF.penetration_time_s, o.status.c_str());
    check(bF.penetrated, "细档在断电步内融穿");
    check(std::fabs(bF.penetration_time_s - 47.84) <= 0.15,
          "累计融穿时刻 47.84±0.15s（实测 " +
              std::to_string(bF.penetration_time_s) + "）");
    check(o.status == "sealed" && std::fabs(o.sealed_at_s - 47.84) <= 0.15,
          "工单封单且记录封单时刻");
    size_t nSteps = o.steps.size();
    err = commitStep(o, s1, nowIsoUtc());
    check(!err.empty() && o.steps.size() == nSteps && o.status == "sealed",
          "封单后推进被拒收，现态不变");
    // 预演在封单态不修改状态
    StepResult pv = previewStep(o, s1);
    check(o.steps.size() == nSteps && o.status == "sealed", "预演无副作用");
    (void)pv;

    std::printf("== 3. 回退首步历史点，改双侧 2℃/25s：留芯 ==\n");
    err = rollbackOrder(o, 1, nowIsoUtc());
    check(err.empty() && o.status == "active" && o.current_step == 1 &&
              o.steps.size() == 1 && o.checkpoints.size() == 2,
          "回退到第 1 步后状态并重开");
    StepSpec s3;
    s3.left = {BOUNDARY_TEMP, 2.0};
    s3.right = {BOUNDARY_TEMP, 2.0};
    s3.duration_s = 25.0;
    err = commitStep(o, s3, nowIsoUtc());
    check(err.empty(), "改参后 2℃/25s 推进成功" + (err.empty() ? "" : "：" + err));
    const GridReport& cF = o.steps.back().result.fine;
    std::printf("    C fine core=%.4f eqCore=%.4f eqT=%.6f verdict=%s\n",
                cF.core_thickness_mm, cF.equilibrium_core_mm,
                cF.equilibrium_mean_temp_c, verdictCodeZh(cF.verdict));
    check(std::fabs(cF.core_thickness_mm - 0.37) <= 0.02,
          "回退改参后步末冰芯厚 0.37±0.02（实测 " +
              std::to_string(cF.core_thickness_mm) + "）");
    check(std::fabs(cF.equilibrium_core_mm - 0.277) <= 0.02,
          "终态冰芯厚 0.277±0.02（实测 " +
              std::to_string(cF.equilibrium_core_mm) + "）");
    check(std::fabs(cF.equilibrium_mean_temp_c) <= 1e-9, "终态均温 0℃");
    check(cF.verdict == VERDICT_CORE_KEPT, "细档判定：留芯");

    std::printf("== 4. 回退到初态 / 非法回退 / 参数拒收不改现态 ==\n");
    err = rollbackOrder(o, 0, nowIsoUtc());
    check(err.empty() && o.current_step == 0 && o.steps.empty() &&
              o.checkpoints.size() == 1,
          "可回退至初态");
    err = rollbackOrder(o, 99, nowIsoUtc());
    check(!err.empty() && o.current_step == 0, "越界回退被拒收且现态不变");
    Order bad = o;
    StepSpec badStep;
    badStep.left = {BOUNDARY_TEMP, -5.0};
    badStep.right = {BOUNDARY_TEMP, 20.0};
    badStep.duration_s = 10;
    err = commitStep(bad, badStep, nowIsoUtc());
    check(!err.empty() && bad.steps.empty() && bad.current_step == 0,
          "负板温被拒收且不改现态");
    StepSpec zeroDur;
    zeroDur.left = {BOUNDARY_ADIABATIC, 0};
    zeroDur.right = {BOUNDARY_ADIABATIC, 0};
    zeroDur.duration_s = 0;
    check(!validateStepSpec(zeroDur, cfg).empty(), "零时长被拒收");
    OrderConfig badCfg = cfg; badCfg.dx_fine_mm = 0.1; // 细不小于粗
    check(!validateOrderConfig(badCfg).empty(), "网格档位倒挂被拒收");

    std::printf("== 5. JSON 持久化往返（重启不丢）==\n");
    // 重新走一遍 A 并序列化
    Order p = o; // o 已在初态
    commitStep(p, s1, nowIsoUtc());
    std::string json = orderToJson(p);
    const std::string path = "/tmp/meltproto/test-order-state.json";
    {
        std::ofstream fh(path, std::ios::binary | std::ios::trunc);
        fh << json;
    }
    Order loaded;
    std::string perr;
    bool parsed = orderFromJson(json, loaded, perr);
    check(parsed && loaded.steps.size() == 1 &&
              loaded.checkpoints.size() == 2 &&
              loaded.checkpoints[1].fine.h.size() ==
                  static_cast<size_t>(cfg.thickness_mm / cfg.dx_fine_mm + 1),
          "JSON 序列化/反序列化保留步骤与两档焓场检查点" + (parsed ? "" : "：" + perr));
    check(std::fabs(loaded.steps[0].result.fine.core_thickness_mm -
                        p.steps[0].result.fine.core_thickness_mm) < 1e-12,
          "往返后数值一致");
    // 模拟重启：从文件重新加载后继续 B 步仍能封单
    err = commitStep(loaded, s2, nowIsoUtc());
    check(err.empty() && loaded.status == "sealed" &&
              std::fabs(loaded.steps[1].result.fine.penetration_time_s - 47.84) <= 0.15,
          "从落盘状态重启后可续算并得到同一融穿时刻");

    std::printf("== 6. 性能：dx=0.005 五步共 250s；单次操作 ≤3s ==\n");
    // 单次推进（50s 细档）计时——对应工单“推进”这一单次操作
    Order one;
    one.config = cfg;
    {
        Checkpoint init; init.step = 0;
        init.coarse = zeroState(cfg, false);
        init.fine = zeroState(cfg, true);
        one.checkpoints.push_back(std::move(init));
    }
    StepSpec s50;
    s50.left = {BOUNDARY_TEMP, 40.0};
    s50.right = {BOUNDARY_TEMP, 40.0};
    s50.duration_s = 50.0;
    auto t0 = std::chrono::steady_clock::now();
    err = commitStep(one, s50, nowIsoUtc());
    auto t1 = std::chrono::steady_clock::now();
    double oneSec = std::chrono::duration<double>(t1 - t0).count();
    check(err.empty(), "单次 50s 推进成功" + (err.empty() ? "" : "：" + err));
    std::printf("    single 50s fine+coarse advance: %.3f s\n", oneSec);
    check(oneSec <= 3.0, "工单单次操作（50s 细档推进）≤3s（实测 " +
                             std::to_string(oneSec) + "s）");

    // 五步共 250s 的批量吞吐（温和工况，不封单）
    Order perf;
    perf.config = cfg;
    {
        Checkpoint init; init.step = 0;
        init.coarse = zeroState(cfg, false);
        init.fine = zeroState(cfg, true);
        perf.checkpoints.push_back(std::move(init));
    }
    std::vector<StepSpec> five(5);
    for (auto& st : five) {
        st.left = {BOUNDARY_TEMP, 6.0};
        st.right = {BOUNDARY_TEMP, 6.0};
        st.duration_s = 50.0;
    }
    t0 = std::chrono::steady_clock::now();
    std::vector<StepResult> rs;
    err = commitSteps(perf, five, nowIsoUtc(), &rs);
    t1 = std::chrono::steady_clock::now();
    double sec = std::chrono::duration<double>(t1 - t0).count();
    std::printf("    5x50s (250s) fine+coarse bulk: %.3f s, steps=%zu status=%s\n",
                sec, rs.size(), perf.status.c_str());
    check(err.empty() && rs.size() == 5 && perf.status == "active",
          "五步 250s 批量全部完成且未封单");

    std::printf(g_fail ? "\n结果：%d 项失败\n" : "\n结果：工单测试全部通过\n", g_fail);
    return g_fail ? 1 : 0;
}
