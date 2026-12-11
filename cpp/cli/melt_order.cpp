// melt_order 命令行：冰砖工单引擎的 JSON 协议入口。
//
// 用法示例（请求 JSON 也可用 --request-file 或 --request-stdin 传入）：
//   melt_order --state /data/order.json --action create
//     --request '{"config":{"thickness_mm":6,"dx_coarse_mm":0.05,"dx_fine_mm":0.005}}'
//   melt_order --state /data/order.json --action advance
//     --request '{"step":{"left":{"mode":"temp","T_c":90},
//                         "right":{"mode":"temp","T_c":60},"duration_s":30}}'
//   melt_order --state /data/order.json --action preview --request '{...}'
//   melt_order --state /data/order.json --action rollback --request '{"to_step":1}'
//   melt_order --state /data/order.json --action run --request '{"steps":[...]}'
//   melt_order selftest
#include "melt/melt_order.hpp"

int main(int argc, char** argv) {
    return melt::orderCliMain(argc, argv);
}
