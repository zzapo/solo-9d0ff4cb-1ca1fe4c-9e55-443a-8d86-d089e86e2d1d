// melt_cli.cpp
// 命令行求解器：解析 --key=value 参数，输出 JSON（无第三方依赖）。
// 示例：
//   melt_cli --T1=40 --tCool=100 --T2=5 --targetLo=4.05 --targetHi=4.18
//            --dxCoarse=0.10 --dxFine=0.05
#include "melt/melt_solver.hpp"
#include "melt/melt_order.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

namespace {

double getNum(const std::map<std::string, std::string>& a, const char* key,
              double def) {
    auto it = a.find(key);
    if (it == a.end()) return def;
    return std::strtod(it->second.c_str(), nullptr);
}
int getInt(const std::map<std::string, std::string>& a, const char* key,
           int def) {
    auto it = a.find(key);
    if (it == a.end()) return def;
    return std::atoi(it->second.c_str());
}

melt::CaseInput baseCase(const std::map<std::string, std::string>& a) {
    melt::CaseInput in;
    in.T1         = getNum(a, "T1", in.T1);
    in.tCool      = getNum(a, "tCool", in.tCool);
    in.T2         = getNum(a, "T2", in.T2);
    in.targetLo   = getNum(a, "targetLo", in.targetLo);
    in.targetHi   = getNum(a, "targetHi", in.targetHi);
    in.timerFirst = getNum(a, "timerFirst", in.timerFirst);
    in.timerStep  = getNum(a, "timerStep", in.timerStep);
    in.timerCount = getInt(a, "timerCount", in.timerCount);
    in.endTime    = getNum(a, "endTime", in.endTime);
    in.domainLen  = getNum(a, "domainLen", in.domainLen);
    in.foNumber   = getNum(a, "foNumber", in.foNumber);
    in.mat.alpha  = getNum(a, "alpha", in.mat.alpha);
    in.mat.c      = getNum(a, "c", in.mat.c);
    in.mat.L      = getNum(a, "latent", in.mat.L);
    return in;
}

void printSweep(const melt::SweepResult& sw, const char* label, int indent) {
    std::printf("%*s\"%s\": {\n", indent, "", label);
    std::printf("%*s\"dx_mm\": %.6g,\n", indent + 2, "", sw.dx);
    std::printf("%*s\"time_step_s\": %.6g,\n", indent + 2, "", sw.timeStep);
    std::printf("%*s\"steps_per_case\": %ld,\n", indent + 2, "",
                sw.stepsPerCase);
    std::printf("%*s\"cell_count\": %d,\n", indent + 2, "", sw.cellCount);
    std::printf("%*s\"rows\": [\n", indent + 2, "");
    for (size_t i = 0; i < sw.rows.size(); ++i) {
        const auto& r = sw.rows[i];
        std::printf(
            "%*s{\"cutoff_s\": %.6g, \"final_depth_mm\": %.4f, "
            "\"front_at_end_mm\": %.4f, \"qualified\": %s}%s\n",
            indent + 4, "", r.cutoffTime, r.finalDepth, r.frontAtEnd,
            r.qualified ? "true" : "false",
            i + 1 == sw.rows.size() ? "" : ",");
    }
    std::printf("%*s],\n", indent + 2, "");
    std::printf("%*s\"warnings\": [", indent + 2, "");
    for (size_t i = 0; i < sw.warnings.size(); ++i)
        std::printf("%s\"%s\"", i ? ", " : "", sw.warnings[i].c_str());
    std::printf("]\n");
    std::printf("%*s}", indent, "");
}

} // namespace

int main(int argc, char** argv) {
    // 冰砖工单子命令：melt_cli order <order-cli 参数...>（与 melt_order 同一入口）
    if (argc >= 2 && std::string(argv[1]) == "order")
        return melt::orderCliMain(argc - 1, argv + 1);

    std::map<std::string, std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string tok = argv[i];
        if (tok.rfind("--", 0) != 0) continue;
        auto eq = tok.find('=');
        if (eq == std::string::npos)
            args[tok.substr(2)] = "1";
        else
            args[tok.substr(2, eq - 2)] = tok.substr(eq + 1);
    }

    melt::CaseInput in = baseCase(args);
    const double dxC = getNum(args, "dxCoarse", 0.10);
    const double dxF = getNum(args, "dxFine", 0.05);

    const std::string err = melt::validate(in);
    if (!err.empty()) {
        std::printf("{\"error\": \"%s\"}\n", err.c_str());
        return 2;
    }

    melt::CaseInput coarse = in; coarse.dx = dxC;
    melt::CaseInput fine   = in; fine.dx   = dxF;

    melt::SweepResult swC = melt::runSweep(coarse, false); // 合格判定只以细档为准
    melt::SweepResult swF = melt::runSweep(fine, true);

    std::printf("{\n");
    std::printf("  \"input\": {\"T1\": %.6g, \"tCool\": %.6g, \"T2\": %.6g, "
                "\"targetLo\": %.6g, \"targetHi\": %.6g},\n",
                in.T1, in.tCool, in.T2, in.targetLo, in.targetHi);
    printSweep(swC, "coarse", 2);
    std::printf(",\n");
    printSweep(swF, "fine", 2);
    std::printf(",\n");
    std::printf("  \"qualified_cutoffs_s\": [");
    bool first = true;
    for (const auto& r : swF.rows)
        if (r.qualified) {
            std::printf("%s%.6g", first ? "" : ", ", r.cutoffTime);
            first = false;
        }
    std::printf("]\n}\n");
    return 0;
}
