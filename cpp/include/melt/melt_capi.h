// melt_capi.h
// 纯 C ABI 封装，供试验室 C/C++ 台架直接链接（静态库或动态库均可）。
// 所有字符串为 UTF-8。返回非空字符串表示错误，调用方须用 melt_free 释放。
#ifndef MELT_CAPI_H
#define MELT_CAPI_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    double T1;          // 初始板温 ℃
    double t_cool;      // 降温时刻 s
    double T2;          // 降温后板温 ℃
    double target_lo;   // 目标融深下限 mm
    double target_hi;   // 目标融深上限 mm
    double timer_first; // 首档 s
    double timer_step;  // 档距 s
    int    timer_count; // 档位数
    double dx;          // 空间分辨率 mm
    double end_time;    // 模拟结束时刻 s
    double domain_len;  // 计算域长度 mm
    double fo_number;   // 显式傅里叶数 (0,0.5)
    double alpha;       // 热扩散率 mm^2/s
    double c;           // 比热 J/(g K)
    double latent;      // 潜热 J/g
} melt_case_t;

typedef struct {
    double cutoff_time;  // 断电时刻 s
    double final_depth;  // 最终融深 mm
    double front_at_end; // 结束时刻界面（参考）mm
    int    qualified;    // 是否合格（1/0）
} melt_row_t;

typedef struct {
    double dx;
    double time_step;
    long   steps_per_case;
    int    cell_count;
    int    row_count;
    melt_row_t* rows;        // 长度 row_count，调用方用 melt_free 释放
    char* warning;           // 告警（可空），调用方用 melt_free 释放
    char* error;             // 错误（可空），调用方用 melt_free 释放
} melt_result_t;

// 执行整档扫描；失败时 result.error 非空并返回 0
int melt_run_sweep(const melt_case_t* input, melt_result_t* result);

// 释放本库分配的内存
void melt_free(void* ptr);
void melt_free_result(melt_result_t* result);

#ifdef __cplusplus
}
#endif

#endif // MELT_CAPI_H
