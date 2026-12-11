#!/usr/bin/env python3
"""融冰试算 Web 后端。

仅使用 Python 标准库：
  - 静态文件服务（web/static）
  - POST /api/calc 校验入参后以子进程调用 C++ 求解器 melt_cli，转发 JSON

求解逻辑全部在 C++ 库中，本服务只做参数校验与进程编排，
便于试验室把同一二进制/库接入 C++ 台架。
"""
import json
import os
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

HERE = os.path.dirname(os.path.abspath(__file__))
STATIC_DIR = os.path.join(HERE, "static")
# 本地开发：../cpp/build/melt_cli；容器内由环境变量 MELT_CLI 指定
DEFAULT_CLI = os.environ.get(
    "MELT_CLI",
    os.path.normpath(os.path.join(HERE, "..", "cpp", "build", "melt_cli")),
)

# 入参字段 -> (CLI 参数名, 类型, 下限, 上限)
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

_solver_lock = threading.Lock()  # 串行化重计算，避免细档并发占满 CPU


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


class Handler(BaseHTTPRequestHandler):
    server_version = "MeltCalc/1.0"

    def _send_json(self, code, obj):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = urlparse(self.path).path
        if path in ("/", "/index.html"):
            return self._serve_file("index.html", "text/html; charset=utf-8")
        if path == "/app.js":
            return self._serve_file("app.js", "application/javascript; charset=utf-8")
        if path == "/styles.css":
            return self._serve_file("styles.css", "text/css; charset=utf-8")
        if path == "/healthz":
            return self._send_json(200, {"status": "ok"})
        self._send_json(404, {"error": "not found"})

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

    def do_POST(self):
        if urlparse(self.path).path != "/api/calc":
            return self._send_json(404, {"error": "not found"})
        try:
            length = int(self.headers.get("Content-Length", "0"))
            raw = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
        except (ValueError, UnicodeDecodeError):
            return self._send_json(400, {"error": "请求体不是合法 JSON"})

        params, err = validate_payload(raw)
        if err:
            return self._send_json(400, {"error": err})

        with _solver_lock:
            result, err = run_solver(params)
        if err:
            return self._send_json(500, {"error": err})
        self._send_json(200, result)

    def log_message(self, fmt, *args):  # 精简日志
        print("[http] " + (fmt % args))


def main():
    if not os.path.exists(DEFAULT_CLI):
        print(f"[warn] 求解器尚未构建：{DEFAULT_CLI}（容器内会在镜像构建时生成）")
    port = int(os.environ.get("PORT", "8080"))
    server = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    print(f"融冰试算服务监听 http://0.0.0.0:{port}  (CLI={DEFAULT_CLI})")
    server.serve_forever()


if __name__ == "__main__":
    main()
