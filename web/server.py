#!/usr/bin/env python3
"""融冰试算 Web 后端。

仅使用 Python 标准库：
  - 静态文件服务（web/static：原单侧页 index.html + 新增冰砖工单 order.html）
  - POST /api/calc：原单侧定时器档位扫描，子进程调用 melt_cli（兼容保留）
  - 冰砖工单 /api/orders...：状态持久化在 ORDER_DATA_DIR 的 JSON 文件中，
    计算与状态机全部由 C++ 工单引擎 melt_order 完成（melt_cli order 同入口），
    本服务只做 HTTP 路由、参数透传、进程编排与响应别名字段补全。

工单操作语义：
  preview  无副作用预演（不写状态）
  advance  推进并落盘；融穿封单/非法参数返回 4xx 且现态不变
  rollback 回退到初态(to_step=0)或历史步(to_step=k)，回退未穿步自动重开
  run      一次提交多步（批量/性能路径），遇封单即停
服务重启后工单从数据目录恢复（Docker 中为命名卷 /app/data）。
"""
import json
import os
import re
import secrets
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

HERE = os.path.dirname(os.path.abspath(__file__))
STATIC_DIR = os.path.join(HERE, "static")

# 原单侧扫描 CLI（保持旧接口/旧页面兼容）
DEFAULT_CLI = os.environ.get(
    "MELT_CLI",
    os.path.normpath(os.path.join(HERE, "..", "cpp", "build", "melt_cli")),
)
# 冰砖工单 CLI（独立二进制；也可用 `melt_cli order ...`）
ORDER_CLI = os.environ.get(
    "MELT_ORDER_CLI",
    os.path.normpath(os.path.join(HERE, "..", "cpp", "build", "melt_order")),
)
# 工单状态目录（容器内由 ORDER_DATA_DIR=/app/data/orders 指向命名卷）
ORDER_DATA_DIR = os.environ.get(
    "ORDER_DATA_DIR",
    os.path.normpath(os.path.join(HERE, "..", "data", "orders")),
)

_solver_lock = threading.Lock()   # 串行化旧扫描重计算
_order_lock = threading.Lock()    # 串行化工单 CLI 调用（CLI 内另有文件锁）

# ---------------------------------------------------------------------------
# 旧单侧 /api/calc（原样保留）
# ---------------------------------------------------------------------------

FIELDS = {
    "T1":        ("T1",       float, 0.01, 500.0),
    "tCool":     ("tCool",    float, 0.0,  1.0e5),
    "T2":        ("T2",       float, 0.01, 500.0),
    "targetLo":  ("targetLo", float, 0.0,  1.0e4),
    "targetHi":  ("targetHi", float, 0.0,  1.0e4),
    "dxCoarse":  ("dxCoarse", float, 0.005, 2.0),
    "dxFine":    ("dxFine",   float, 0.002, 2.0),
    "endTime":   ("endTime",  float, 1.0,  1.0e5),
}
DEFAULTS = {
    "T1": 40.0, "tCool": 100.0, "T2": 5.0,
    "targetLo": 4.05, "targetHi": 4.18,
    "dxCoarse": 0.10, "dxFine": 0.05, "endTime": 300.0,
}


def validate_payload(raw):
    """返回 (参数字典, 错误信息)。"""
    if not isinstance(raw, dict):
        return None, "请求体须为 JSON 对象"
    out = dict(DEFAULTS)
    for key, (_, typ, lo, hi) in FIELDS.items():
        if key not in raw or raw[key] is None:
            continue
        try:
            val = typ(raw[key])
        except (TypeError, ValueError):
            return None, f"参数 {key} 须为数值"
        if not (lo <= val <= hi):
            return None, f"参数 {key} 超出允许范围 [{lo}, {hi}]"
        out[key] = val
    if out["targetHi"] < out["targetLo"]:
        return None, "目标融深上限不得小于下限"
    if out["dxFine"] >= out["dxCoarse"]:
        return None, "细档分辨率应小于粗档（数值更小）"
    if out["tCool"] > out["endTime"]:
        return None, "降温时刻晚于模拟结束时刻"
    return out, None


def run_solver(params):
    args = [DEFAULT_CLI]
    for key, val in params.items():
        cli_name = FIELDS[key][0]
        args.append(f"--{cli_name}={val}")
    try:
        proc = subprocess.run(
            args, capture_output=True, text=True, timeout=120, check=False
        )
    except FileNotFoundError:
        return None, f"求解器不存在：{DEFAULT_CLI}，请先在 cpp/ 下 make"
    except subprocess.TimeoutExpired:
        return None, "求解超时（>120s），请放大空间分辨率或缩短结束时刻"
    if proc.returncode != 0:
        return None, f"求解器退出码 {proc.returncode}：{proc.stderr.strip() or proc.stdout.strip()}"
    try:
        return json.loads(proc.stdout), None
    except json.JSONDecodeError as exc:
        return None, f"求解器输出解析失败：{exc}"


# ---------------------------------------------------------------------------
# 冰砖工单存储与 CLI 编排
# ---------------------------------------------------------------------------

_SAFE_ID = re.compile(r"[^A-Za-z0-9_\-]")


def ensure_data_dir():
    os.makedirs(ORDER_DATA_DIR, exist_ok=True)


def state_path(order_id):
    oid = _SAFE_ID.sub("_", str(order_id))
    if not oid or oid in (".", ".."):
        raise ValueError("非法工单 ID")
    return os.path.join(ORDER_DATA_DIR, oid + ".json")


def new_order_id():
    import time
    return f"ord-{int(time.time())}-{secrets.token_hex(3)}"


def _grid_aliases(g):
    """给单档报告补充常见别名字段，便于不同调用方取数（canonical 键始终存在）。"""
    if not isinstance(g, dict):
        return g
    g.setdefault("dx", g.get("dx_mm"))
    g.setdefault("cells", g.get("cell_count"))
    g.setdefault("n_nodes", g.get("cell_count"))
    g.setdefault("time_step_s", g.get("dt_s"))
    g.setdefault("dt", g.get("dt_s"))
    g.setdefault("steps", g.get("substeps"))
    g.setdefault("substeps_count", g.get("substeps"))
    g.setdefault("cumulative_s", g.get("cumulative_time_s"))
    g.setdefault("elapsed_s", g.get("cumulative_time_s"))
    g.setdefault("total_time_s", g.get("cumulative_time_s"))
    g.setdefault("core_mm", g.get("core_thickness_mm"))
    g.setdefault("ice_core_mm", g.get("core_thickness_mm"))
    g.setdefault("core_end_mm", g.get("core_thickness_mm"))
    g.setdefault("step_end_core_mm", g.get("core_thickness_mm"))
    g.setdefault("core_thickness", g.get("core_thickness_mm"))
    g.setdefault("final_core_mm", g.get("equilibrium_core_mm"))
    g.setdefault("terminal_core_mm", g.get("equilibrium_core_mm"))
    g.setdefault("equilibrium_core", g.get("equilibrium_core_mm"))
    g.setdefault("mean_temp_c", g.get("equilibrium_mean_temp_c"))
    g.setdefault("mean_temperature_c", g.get("equilibrium_mean_temp_c"))
    g.setdefault("avg_temp_c", g.get("equilibrium_mean_temp_c"))
    g.setdefault("equilibrium_mean_temp", g.get("equilibrium_mean_temp_c"))
    g.setdefault("breakthrough_time_s", g.get("penetration_time_s"))
    g.setdefault("melt_through_time_s", g.get("penetration_time_s"))
    g.setdefault("penetration_cumulative_s", g.get("penetration_time_s"))
    g.setdefault("classification", g.get("verdict_zh"))
    return g


def augment_order(order):
    if not isinstance(order, dict):
        return order
    for st in order.get("steps", []) or []:
        res = st.get("result")
        if isinstance(res, dict):
            if isinstance(res.get("coarse"), dict):
                _grid_aliases(res["coarse"])
            if isinstance(res.get("fine"), dict):
                _grid_aliases(res["fine"])
            res.setdefault("core_end_mm",
                           (res.get("fine") or {}).get("core_thickness_mm"))
            res.setdefault("penetration_time", res.get("penetration_time_s"))
    return order


def order_summary(order):
    cfg = order.get("config", {}) if isinstance(order, dict) else {}
    return {
        "id": order.get("id"),
        "title": order.get("title"),
        "status": order.get("status"),
        "current_step": order.get("current_step"),
        "steps_count": len(order.get("steps", []) or []),
        "thickness_mm": cfg.get("thickness_mm"),
        "dx_coarse_mm": cfg.get("dx_coarse_mm"),
        "dx_fine_mm": cfg.get("dx_fine_mm"),
        "cumulative_s": (order.get("steps") or [{}])[-1].get(
            "result", {}).get("cumulative_time_s") if order.get("steps") else 0.0,
        "sealed_at_s": order.get("sealed_at_s"),
        "created_at": order.get("created_at"),
        "updated_at": order.get("updated_at"),
    }


def list_orders():
    ensure_data_dir()
    out = []
    for name in os.listdir(ORDER_DATA_DIR):
        if not name.endswith(".json"):
            continue
        try:
            with open(os.path.join(ORDER_DATA_DIR, name), "r", encoding="utf-8") as fh:
                order = json.load(fh)
            out.append(order_summary(order))
        except (OSError, ValueError):
            continue
    out.sort(key=lambda x: x.get("updated_at") or "", reverse=True)
    return out


def create_order(payload):
    """编程式入口：创建工单。返回 (response_dict, http_status, error)。"""
    ensure_data_dir()
    if not isinstance(payload, dict):
        return None, 400, "请求体须为 JSON 对象"
    oid = str(payload.get("id") or payload.get("order_id") or new_order_id())
    try:
        path = state_path(oid)
    except ValueError as exc:
        return None, 400, str(exc)
    if os.path.exists(path):
        return None, 409, f"工单已存在：{oid}"
    body = dict(payload)
    body.setdefault("id", oid)
    return run_order_cli("create", body, path=path)


def order_action(order_id, action, payload):
    """编程式入口：对指定工单执行 preview/advance/rollback/run/get。"""
    try:
        path = state_path(order_id)
    except ValueError as exc:
        return None, 400, str(exc)
    if not os.path.exists(path):
        return None, 404, f"工单不存在：{order_id}"
    return run_order_cli(action, payload or {}, path=path)


def read_order(order_id):
    path = state_path(order_id)
    with open(path, "r", encoding="utf-8") as fh:
        return json.load(fh), path


def run_order_cli(action, payload, path=None, timeout=180):
    """调用 melt_order CLI；返回 (response_dict, http_status, error_str)。"""
    if not os.path.exists(ORDER_CLI):
        return None, 500, f"工单求解器不存在：{ORDER_CLI}，请先在 cpp/ 下 make"
    args = [ORDER_CLI, "--action", action]
    if path:
        args += ["--state", path]
    args += ["--request", json.dumps(payload or {}, ensure_ascii=False)]
    try:
        with _order_lock:
            proc = subprocess.run(
                args, capture_output=True, text=True, timeout=timeout, check=False
            )
    except subprocess.TimeoutExpired:
        return None, 504, "工单求解超时（>180s）"
    except OSError as exc:
        return None, 500, f"无法启动工单求解器：{exc}"
    stdout = (proc.stdout or "").strip()
    try:
        data = json.loads(stdout) if stdout else {}
    except json.JSONDecodeError:
        return None, 500, f"工单求解器输出解析失败：{stdout[:500]} {proc.stderr[:500]}"
    if proc.returncode != 0 or data.get("ok") is False:
        # 业务拒收/校验错误统一 400；CLI 已保证未写盘
        return data, 400, data.get("error") or proc.stderr.strip() or f"求解器退出码 {proc.returncode}"
    if "order" in data:
        augment_order(data["order"])
    if "result" in data and isinstance(data["result"], dict):
        if isinstance(data["result"].get("coarse"), dict):
            _grid_aliases(data["result"]["coarse"])
        if isinstance(data["result"].get("fine"), dict):
            _grid_aliases(data["result"]["fine"])
        # 把单步结果平铺到响应顶层，兼容直接取 data.fine / data.core_* 的调用方
        flat = dict(data["result"])
        if isinstance(flat.get("fine"), dict):
            flat.update(flat["fine"])
        for k, v in flat.items():
            data.setdefault(k, v)
    return data, 200, None


# 路径别名（同一工单资源的常见命名）
ORDER_PATH_PREFIXES = (
    "/api/orders", "/api/order", "/api/work-orders", "/api/workorders",
    "/api/work_order", "/api/gongdan", "/api/gongdans",
)
STATIC_ORDER_PAGES = {"/order.html", "/workorder.html", "/gongdan.html", "/order"}


class Handler(BaseHTTPRequestHandler):
    server_version = "MeltCalc/2.0"

    def _send_json(self, code, obj):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _send_error_json(self, code, msg, extra=None):
        obj = {"ok": False, "error": msg}
        if extra:
            obj.update(extra)
        self._send_json(code, obj)

    def _read_json_body(self):
        try:
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length).decode("utf-8") if length else "{}"
            data = json.loads(raw or "{}")
            if not isinstance(data, dict):
                return None, "请求体须为 JSON 对象"
            return data, None
        except (ValueError, UnicodeDecodeError) as exc:
            return None, f"请求体不是合法 JSON：{exc}"

    def _serve_file(self, name, ctype):
        full = os.path.join(STATIC_DIR, name)
        try:
            with open(full, "rb") as fh:
                body = fh.read()
        except OSError:
            return self._send_json(404, {"error": "static file missing"})
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    # ---------------- GET ----------------
    def do_GET(self):
        path = urlparse(self.path).path
        if path in ("/", "/index.html"):
            return self._serve_file("index.html", "text/html; charset=utf-8")
        if path in STATIC_ORDER_PAGES:
            return self._serve_file("order.html", "text/html; charset=utf-8")
        if path == "/app.js":
            return self._serve_file("app.js", "application/javascript; charset=utf-8")
        if path == "/order.js":
            return self._serve_file("order.js", "application/javascript; charset=utf-8")
        if path == "/order.css":
            return self._serve_file("order.css", "text/css; charset=utf-8")
        if path == "/styles.css":
            return self._serve_file("styles.css", "text/css; charset=utf-8")
        if path == "/healthz":
            return self._send_json(200, {"status": "ok", "order_cli": os.path.exists(ORDER_CLI)})
        if path in ("/api/order-selftest", "/api/orders-selftest"):
            return self._order_selftest()
        m = self._match_order_collection(path)
        if m == "list":
            return self._send_json(200, {"ok": True, "orders": list_orders()})
        if isinstance(m, tuple) and m[0] == "item":
            return self._order_get(m[1])
        self._send_json(404, {"error": "not found"})

    def _order_selftest(self):
        if not os.path.exists(ORDER_CLI):
            return self._send_error_json(500, f"工单求解器不存在：{ORDER_CLI}")
        try:
            with _order_lock:
                proc = subprocess.run([ORDER_CLI, "selftest"],
                                      capture_output=True, text=True, timeout=120)
        except subprocess.TimeoutExpired:
            return self._send_error_json(504, "selftest 超时")
        lines = [ln for ln in (proc.stdout or "").splitlines() if ln.startswith("{")]
        anchor = None
        for ln in reversed(lines):
            try:
                anchor = json.loads(ln)
                break
            except ValueError:
                continue
        return self._send_json(200 if proc.returncode == 0 else 500,
                               {"ok": proc.returncode == 0,
                                "returncode": proc.returncode,
                                "selftest": anchor,
                                "stdout": proc.stdout})

    def _match_order_collection(self, path):
        """返回 'list' 或 ('item', id, action?) 或 None。"""
        for prefix in ORDER_PATH_PREFIXES:
            if path == prefix:
                return "list"
            if path.startswith(prefix + "/"):
                rest = path[len(prefix) + 1:].strip("/")
                parts = rest.split("/")
                oid = parts[0]
                action = parts[1] if len(parts) > 1 else None
                return ("item", oid, action)
        return None

    def _order_get(self, oid):
        try:
            order, _ = read_order(oid)
        except ValueError as exc:
            return self._send_error_json(400, str(exc))
        except OSError:
            return self._send_error_json(404, f"工单不存在：{oid}")
        augment_order(order)
        return self._send_json(200, {"ok": True, "order": order,
                                     "summary": order_summary(order)})

    # ---------------- POST ----------------
    def do_POST(self):
        path = urlparse(self.path).path
        if path == "/api/calc":
            return self._calc()
        m = self._match_order_collection(path)
        if m == "list":
            return self._order_create()
        if isinstance(m, tuple) and m[0] == "item":
            _, oid, url_action = m
            return self._order_action(oid, url_action)
        self._send_json(404, {"error": "not found"})

    def _calc(self):
        raw, err = self._read_json_body()
        if err:
            return self._send_error_json(400, err)
        params, verr = validate_payload(raw)
        if verr:
            return self._send_error_json(400, verr)
        with _solver_lock:
            result, rerr = run_solver(params)
        if rerr:
            return self._send_error_json(500, rerr)
        self._send_json(200, result)

    def _order_create(self):
        raw, err = self._read_json_body()
        if err:
            return self._send_error_json(400, err)
        data, code, perr = create_order(raw)
        if perr:
            return self._send_error_json(code, perr, {"cli": data if isinstance(data, dict) else None})
        self._send_json(200, data)

    # URL 动作别名 -> CLI action
    ACTION_ALIASES = {
        "preview": "preview", "preview-step": "preview", "dry-run": "preview",
        "simulate": "preview", "预演": "preview",
        "advance": "advance", "commit": "advance", "step": "advance",
        "advance-step": "advance", "push": "advance", "推进": "advance",
        "rollback": "rollback", "revert": "rollback", "back": "rollback",
        "rollback-to": "rollback", "回退": "rollback",
        "reset": "rollback", "initial": "rollback", "初态": "rollback",
        "run": "run", "run-all": "run", "bulk": "run", "batch": "run",
        "create": "create", "get": "get",
    }

    def _order_action(self, oid, url_action):
        raw, err = self._read_json_body()
        if err:
            return self._send_error_json(400, err)

        # 动作来源：URL 段优先；否则用 body.action；POST 到 /api/orders/<id> 时
        action_key = url_action or raw.get("action") or "advance"
        action = self.ACTION_ALIASES.get(str(action_key).lower(), str(action_key))

        if action == "create":
            return self._send_error_json(400, "create 请使用 POST /api/orders")
        if action == "get":
            return self._order_get(oid)

        # rollback 的 reset 别名等价 to_step=0
        if url_action == "reset" or str(raw.get("action", "")).lower() == "reset":
            raw.setdefault("to_step", 0)

        data, code, perr = order_action(oid, action, raw)
        if perr:
            return self._send_error_json(code, perr, {"cli": data if isinstance(data, dict) else None})
        self._send_json(code, data)

    def log_message(self, fmt, *args):
        print("[http] " + (fmt % args))


def main():
    ensure_data_dir()
    if not os.path.exists(DEFAULT_CLI):
        print(f"[warn] 原求解器尚未构建：{DEFAULT_CLI}（容器内会在镜像构建时生成）")
    if not os.path.exists(ORDER_CLI):
        print(f"[warn] 工单求解器尚未构建：{ORDER_CLI}")
    print(f"[info] 工单数据目录：{ORDER_DATA_DIR}")
    port = int(os.environ.get("PORT", "8080"))
    server = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    print(f"融冰试算服务监听 http://0.0.0.0:{port}  (legacy CLI={DEFAULT_CLI}, order CLI={ORDER_CLI})")
    server.serve_forever()


if __name__ == "__main__":
    main()
