// test_melt.cpp
// 验收测试：Stefan 解析解校验、题目硬性指标、参数校验与接口冒烟。
// 退出码 0 表示全部通过。
#include "melt/melt_solver.hpp"
#include "melt/melt_capi.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

static int g_fail = 0;
static void check(bool cond, const std::string& msg) {
    if (cond) {
        std::printf("  [PASS] %s\n", msg.c_str());
    } else {
        std::printf("  [FAIL] %s\n", msg.c_str());
        ++g_fail;
    }
}

// Stefan 相似解根：lambda*erf(lambda)*exp(lambda^2) = Ste/sqrt(pi)
static double stefanLambda(double Ste) {
    double lam = 0.5;
    for (int i = 0; i < 100; ++i) {
        double f = lam * std::erf(lam) * std::exp(lam * lam) -
                   Ste / std::sqrt(M_PI);
        double df = std::erf(lam) * std::exp(lam * lam) * (1 + 2 * lam * lam) +
                    lam * std::exp(lam * lam) * 2 / std::sqrt(M_PI);
        lam -= f / df;
    }
    return lam;
}

int main() {
    using namespace melt;

    std::printf("== 1. 纯 Stefan 解析解校验（能量当量融深）==\n");
    {
        const double alpha = 0.14, c = 4.2, L = 334.0;
        struct P { double Tw, t; } cases[] = {{40, 30}, {40, 100}, {5, 300}};
        for (auto cs : cases) {
            CaseInput in;
            in.T1 = cs.Tw; in.tCool = 1e9; in.T2 = cs.Tw;
            in.endTime = cs.t; in.domainLen = 12.0;
            double Ste = c * cs.Tw / L;
            double lam = stefanLambda(Ste);
            double sLat = 2 * lam * std::sqrt(alpha * cs.t);
            // 显热（数值积分解析剖面）
            double es = 0.0; const int M = 200000;
            for (int i = 0; i < M; ++i) {
                double x = (i + 0.5) * sLat / M;
                double eta = x / (2 * std::sqrt(alpha * cs.t));
                double T = cs.Tw * (1 - std::erf(eta) / std::erf(lam));
                es += c * T * sLat / M;
            }
            double exact = (L * sLat + es) / L;
            in.dx = 0.05;
            CutoffResult r = simulateCutoff(in, 1e9);
            double rel = std::fabs(r.finalDepth - exact) / exact;
            check(rel < 2e-4,
                  "Tw=" + std::to_string((int)cs.Tw) + " t=" +
                      std::to_string((int)cs.t) +
                      " 能量融深相对误差<0.02%（实测 " +
                      std::to_string(rel * 100) + "%）");
        }
    }

    std::printf("== 2. 题目硬性指标：40℃/100s 降 5℃，目标 4.05~4.18 ==\n");
    {
        CaseInput in;
        in.T1 = 40; in.tCool = 100; in.T2 = 5;
        in.targetLo = 4.05; in.targetHi = 4.18;

        for (double dx : {0.10, 0.05}) {
            in.dx = dx;
            // 两档各自标记，便于横向比较；页面上最终判定以细档为准
            SweepResult sw = runSweep(in, true);
            std::string got;
            for (auto& r : sw.rows)
                if (r.qualified) { if (!got.empty()) got += ","; got += std::to_string((int)r.cutoffTime); }
            check(got == "90,210,240",
                  "dx=" + std::to_string(dx) + " 合格档为 90,210,240（实测 " + got + "）");
            auto it = sw.rows.begin();
            while (it != sw.rows.end() && it->cutoffTime != 120) ++it;
            check(it != sw.rows.end() &&
                      std::fabs(it->finalDepth - 3.915) <= 0.02,
                  "dx=" + std::to_string(dx) + " 120s 终深 3.915±0.02（实测 " +
                      std::to_string(it->finalDepth) + "）");
            check(sw.warnings.empty(), "dx=" + std::to_string(dx) + " 无远场告警");
        }
    }

    std::printf("== 3. 网格收敛性：细档与更细档差异 ==\n");
    {
        CaseInput a; a.dx = 0.05;
        CaseInput b; b.dx = 0.025;
        double d120a = simulateCutoff(a, 120).finalDepth;
        double d120b = simulateCutoff(b, 120).finalDepth;
        check(std::fabs(d120a - d120b) < 0.002,
              "0.05 与 0.025mm 的 120s 终深差<0.002mm（实测 " +
                  std::to_string(std::fabs(d120a - d120b)) + "）");
    }

    std::printf("== 4. 参数校验 ==\n");
    {
        CaseInput bad; bad.T1 = -1;
        check(!validate(bad).empty(), "负板温被拒绝");
        CaseInput bad2; bad2.foNumber = 0.6;
        check(!validate(bad2).empty(), "越界傅里叶数被拒绝");
        CaseInput bad3; bad3.endTime = 10;
        check(!validate(bad3).empty(), "结束时刻早于最晚断电被拒绝");
        CaseInput ok;
        check(validate(ok).empty(), "默认工况通过校验");
    }

    std::printf("== 5. extern C 接口冒烟 ==\n");
    {
        melt_case_t mc{};
        mc.T1 = 40; mc.t_cool = 100; mc.T2 = 5;
        mc.target_lo = 4.05; mc.target_hi = 4.18;
        mc.timer_first = 30; mc.timer_step = 30; mc.timer_count = 10;
        mc.dx = 0.05; mc.end_time = 300; mc.domain_len = 12; mc.fo_number = 0.45;
        mc.alpha = 0.14; mc.c = 4.2; mc.latent = 334;
        melt_result_t res{};
        int ok = melt_run_sweep(&mc, &res);
        check(ok == 1 && res.row_count == 10, "C 接口返回 10 档");
        int qcount = 0; double d120 = 0;
        for (int i = 0; i < res.row_count; ++i) {
            if (res.rows[i].qualified) ++qcount;
            if (res.rows[i].cutoff_time == 120) d120 = res.rows[i].final_depth;
        }
        check(qcount == 3, "C 接口合格档数量=3（实测 " + std::to_string(qcount) + "）");
        check(std::fabs(d120 - 3.915) <= 0.02, "C 接口 120s 终深达标（实测 " + std::to_string(d120) + "）");
        melt_free_result(&res);
    }

    std::printf(g_fail ? "\n结果：%d 项失败\n" : "\n结果：全部通过\n", g_fail);
    return g_fail ? 1 : 0;
}
