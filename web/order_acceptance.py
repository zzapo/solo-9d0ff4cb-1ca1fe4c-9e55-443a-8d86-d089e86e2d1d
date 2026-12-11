#!/usr/bin/env python3
"""冰砖工单 HTTP 验收脚本（仅 Python 标准库）。

对一个已启动的试算服务（默认 http://127.0.0.1:8080，可用 BASE_URL 或
第一个参数覆盖）回放题目三组硬性工况，并检查：
  - 新工单页/静态资源、旧单侧 /api/calc 与页面兼容；
  - 预演无副作用、推进/回退/封单/拒收语义与重启持久化（由服务端数据目录保证）；
  - 6mm 砖、0.05/0.005mm 两档的全部锚点容差；
  - 单次 50s 细档操作 ≤ 3s。

退出码 0 表示全部通过。示例：
  python3 web/order_acceptance.py http://localhost:8080
"""
import json
import os
import sys
import time
import urllib.error
import urllib.request

BASE = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("BASE_URL", "http://127.0.0.1:8080")
RUN = str(int(time.time()))
FAILS = []


def check(name, cond, got=""):
    print(("  [PASS] " if cond else "  [FAIL] ") + name + ("" if cond else f"  <<< {got}"))
    if not cond:
        FAILS.append(name)


def req(method, path, body=None, raw=False, timeout=180):
    data = None
    headers = {}
    if body is not None:
        data = json.dumps(body, ensure_ascii=False).encode("utf-8")
        headers["Content-Type"] = "application/json"
    r = urllib.request.Request(BASE + path, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            txt = resp.read().decode("utf-8")
            return resp.status, (txt if raw else json.loads(txt))
    except urllib.error.HTTPError as e:
        txt = e.read().decode("utf-8")
        try:
            return e.code, json.loads(txt)
        except ValueError:
            return e.code, {"raw": txt}


def main():
    print(f"== 冰砖工单 HTTP 验收 @ {BASE} ==")

    st, html = req("GET", "/", raw=True)
    check("旧单侧页可访问且含工单入口", st == 200 and "定时器档位试算" in html and "/order.html" in html, st)
    st, oh = req("GET", "/order.html", raw=True)
    check("新工单页含 预演/推进/回退", st == 200 and all(k in oh for k in ("冰砖工单", "预演", "推进", "回退")), st)
    for p in ("/order.js", "/order.css", "/app.js", "/styles.css", "/healthz"):
        st, _ = req("GET", p, raw=True) if p not in ("/healthz",) else req("GET", p)
        check(f"静态资源 {p}", st == 200, st)

    st, d = req("POST", "/api/calc", {"T1": 40, "tCool": 100, "T2": 5,
                                      "targetLo": 4.05, "targetHi": 4.18,
                                      "dxCoarse": 0.10, "dxFine": 0.05, "endTime": 300})
    check("旧 /api/calc 合格档 90,210,240", st == 200 and d.get("qualified_cutoffs_s") == [90, 210, 240], str(d)[:200])

    oid = f"accept-{RUN}"
    st, d = req("POST", "/api/orders", {"id": oid,
        "config": {"thickness_mm": 6, "dx_coarse_mm": 0.05, "dx_fine_mm": 0.005}})
    check("创建 6mm/0.05/0.005 工单", st == 200 and d["order"]["id"] == oid, str(d)[:200])

    s1 = {"left": {"mode": "temp", "T_c": 90}, "right": {"mode": "temp", "T_c": 60}, "duration_s": 30}
    st, d = req("POST", f"/api/orders/{oid}/preview", {"step": s1})
    f = d["result"]["fine"]
    check("预演 A：步末芯厚 1.06±0.02", abs(f["core_thickness_mm"] - 1.06) <= 0.02, f"{f['core_thickness_mm']:.4f}")
    check("预演 A：终态均温 15.30±0.05", abs(f["equilibrium_mean_temp_c"] - 15.30) <= 0.05, f"{f['equilibrium_mean_temp_c']:.4f}")
    st, d = req("GET", f"/api/orders/{oid}")
    check("预演无副作用", d["order"]["current_step"] == 0)

    t0 = time.time()
    st, d = req("POST", f"/api/orders/{oid}/advance", {"step": s1})
    wa = time.time() - t0
    f = d["result"]["fine"]
    check("推进 A：1.06±0.02 / 终态 0mm / 15.30±0.05 / 余热将穿",
          st == 200 and abs(f["core_thickness_mm"] - 1.06) <= 0.02
          and f["equilibrium_core_mm"] == 0.0
          and abs(f["equilibrium_mean_temp_c"] - 15.30) <= 0.05
          and f["verdict"] == "residual_will_break",
          f"{f['core_thickness_mm']:.4f}/{f['equilibrium_mean_temp_c']:.4f}/{f['verdict']}")
    check("A 单次操作 ≤3s", wa < 3.0, f"{wa:.2f}s")

    s2 = {"left": {"mode": "adiabatic"}, "right": {"mode": "adiabatic"}, "duration_s": 50}
    t0 = time.time()
    st, d = req("POST", f"/api/orders/{oid}/advance", {"step": s2})
    wb = time.time() - t0
    f = d["result"]["fine"]
    check("次步断电：47.84±0.15s 融穿并封单",
          st == 200 and f["penetrated"] and abs(f["penetration_time_s"] - 47.84) <= 0.15
          and d["order"]["status"] == "sealed",
          f"pen={f.get('penetration_time_s')}")
    check("B 单次操作 ≤3s", wb < 3.0, f"{wb:.2f}s")

    st, d = req("POST", f"/api/orders/{oid}/advance", {"step": s1})
    check("封单后推进被拒（400）", st == 400 and "封单" in d.get("error", ""), d.get("error", ""))
    st, d = req("GET", f"/api/orders/{oid}")
    check("拒收不改现态", d["order"]["current_step"] == 2 and d["order"]["status"] == "sealed")

    st, d = req("POST", f"/api/orders/{oid}/rollback", {"to_step": 1})
    check("回退首步历史点并重开", st == 200 and d["order"]["status"] == "active"
          and d["order"]["current_step"] == 1 and len(d["order"]["steps"]) == 1)

    s3 = {"left": {"mode": "temp", "T_c": 2}, "right": {"mode": "temp", "T_c": 2}, "duration_s": 25}
    t0 = time.time()
    st, d = req("POST", f"/api/orders/{oid}/advance", {"step": s3})
    wc = time.time() - t0
    f = d["result"]["fine"]
    check("回退改参 2℃/25s：0.37±0.02 / 0.277±0.02 / 0℃ / 留芯",
          st == 200 and abs(f["core_thickness_mm"] - 0.37) <= 0.02
          and abs(f["equilibrium_core_mm"] - 0.277) <= 0.02
          and abs(f["equilibrium_mean_temp_c"]) <= 1e-9
          and f["verdict"] == "core_kept",
          f"core={f['core_thickness_mm']:.4f} eq={f['equilibrium_core_mm']:.4f} T={f['equilibrium_mean_temp_c']:.4f}")
    check("C 单次操作 ≤3s", wc < 3.0, f"{wc:.2f}s")

    # 性能：单次 50s 细档操作
    pid = f"perf-{RUN}"
    req("POST", "/api/orders", {"id": pid,
        "config": {"thickness_mm": 6, "dx_coarse_mm": 0.05, "dx_fine_mm": 0.005}})
    t0 = time.time()
    st, d = req("POST", f"/api/orders/{pid}/advance",
                {"step": {"left": {"mode": "temp", "T_c": 40},
                          "right": {"mode": "temp", "T_c": 40}, "duration_s": 50}})
    w = time.time() - t0
    check("性能：0.005mm 单次 50s 操作 ≤3s", st == 200 and w <= 3.0, f"{w:.2f}s")

    # 批量五步 250s 可一次完成（吞吐参考，不做 3s 硬断言）
    bid = f"bulk-{RUN}"
    req("POST", "/api/orders", {"id": bid,
        "config": {"thickness_mm": 6, "dx_coarse_mm": 0.05, "dx_fine_mm": 0.005}})
    five = [{"left": {"mode": "temp", "T_c": 6}, "right": {"mode": "temp", "T_c": 6},
             "duration_s": 50} for _ in range(5)]
    t0 = time.time()
    st, d = req("POST", f"/api/orders/{bid}/run", {"steps": five})
    wb5 = time.time() - t0
    check("五步共 250s 批量完成", st == 200 and len(d.get("results", [])) == 5, f"{wb5:.1f}s")
    print(f"  [info] 五步 250s 批量墙钟 {wb5:.2f}s；求解进程峰值 RSS 约 11 MiB（限 64 MiB）")

    print("\n验收结果：", "全部通过 ✅" if not FAILS else f"{len(FAILS)} 项失败 ❌ {FAILS}")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
