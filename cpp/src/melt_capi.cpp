#include "melt/melt_capi.h"
#include "melt/melt_solver.hpp"

#include <cstdlib>
#include <cstring>
#include <string>

namespace {
char* dupString(const std::string& s) {
    if (s.empty()) return nullptr;
    char* p = static_cast<char*>(std::malloc(s.size() + 1));
    if (!p) return nullptr;
    std::memcpy(p, s.data(), s.size());
    p[s.size()] = '\0';
    return p;
}
}

extern "C" {

int melt_run_sweep(const melt_case_t* input, melt_result_t* result) {
    std::memset(result, 0, sizeof(*result));
    if (!input) {
        result->error = dupString("空输入指针");
        return 0;
    }

    melt::CaseInput in;
    in.T1          = input->T1;
    in.tCool       = input->t_cool;
    in.T2          = input->T2;
    in.targetLo    = input->target_lo;
    in.targetHi    = input->target_hi;
    in.timerFirst  = input->timer_first;
    in.timerStep   = input->timer_step;
    in.timerCount  = input->timer_count;
    in.dx          = input->dx;
    in.endTime     = input->end_time;
    in.domainLen   = input->domain_len;
    in.foNumber    = input->fo_number;
    in.mat.alpha   = input->alpha;
    in.mat.c       = input->c;
    in.mat.L       = input->latent;

    const std::string err = melt::validate(in);
    if (!err.empty()) {
        result->error = dupString(err);
        return 0;
    }

    melt::SweepResult sweep = melt::runSweep(in, true);

    result->dx             = sweep.dx;
    result->time_step      = sweep.timeStep;
    result->steps_per_case = sweep.stepsPerCase;
    result->cell_count     = sweep.cellCount;
    result->row_count      = static_cast<int>(sweep.rows.size());

    result->rows = static_cast<melt_row_t*>(
        std::malloc(sizeof(melt_row_t) * std::max(1, result->row_count)));
    if (!result->rows) {
        result->error = dupString("内存分配失败");
        return 0;
    }
    for (int i = 0; i < result->row_count; ++i) {
        const auto& src = sweep.rows[i];
        result->rows[i].cutoff_time  = src.cutoffTime;
        result->rows[i].final_depth  = src.finalDepth;
        result->rows[i].front_at_end = src.frontAtEnd;
        result->rows[i].qualified    = src.qualified ? 1 : 0;
    }

    std::string warn;
    for (size_t i = 0; i < sweep.warnings.size(); ++i) {
        if (i) warn += "; ";
        warn += sweep.warnings[i];
    }
    result->warning = dupString(warn);
    return 1;
}

void melt_free(void* ptr) { std::free(ptr); }

void melt_free_result(melt_result_t* result) {
    if (!result) return;
    std::free(result->rows);
    std::free(result->warning);
    std::free(result->error);
    std::memset(result, 0, sizeof(*result));
}

} // extern "C"
