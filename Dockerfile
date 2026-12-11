# 多阶段构建：先用 gcc 编译 C++ 求解库/CLI/工单引擎，再拷入精简 Python 运行时
FROM gcc:13-bookworm AS builder

WORKDIR /build
COPY cpp/ ./cpp/
RUN cd cpp && make clean && make lib cli order

FROM python:3.12-slim-bookworm AS runtime

WORKDIR /app
# 仅拷贝构建产物与 Web 文件，镜像内不含源码编译工具链
COPY --from=builder /build/cpp/build/melt_cli /app/cpp/build/melt_cli
COPY --from=builder /build/cpp/build/melt_order /app/cpp/build/melt_order
COPY --from=builder /build/cpp/build/libmelt.a /app/cpp/lib/libmelt.a
COPY --from=builder /build/cpp/build/libmelt.so /app/cpp/lib/libmelt.so
COPY --from=builder /build/cpp/include /app/cpp/include
COPY web/ /app/web/

ENV MELT_CLI=/app/cpp/build/melt_cli \
    MELT_ORDER_CLI=/app/cpp/build/melt_order \
    ORDER_DATA_DIR=/app/data/orders \
    PORT=8080 \
    PYTHONUNBUFFERED=1

# 工单状态持久化目录（compose 中挂载命名卷）
RUN mkdir -p /app/data/orders
VOLUME ["/app/data"]

# 运行期自检 1：原单侧页硬性工况（合格档 90/210/240）
RUN $MELT_CLI --T1=40 --tCool=100 --T2=5 --targetLo=4.05 --targetHi=4.18 \
    | python3 -c "import sys,json; d=json.load(sys.stdin); assert d['qualified_cutoffs_s']==[90,210,240]"
# 运行期自检 2：冰砖工单三组硬性锚点（1.06/15.30、47.84 封单、0.37/0.277/0 留芯）
RUN $MELT_ORDER_CLI selftest | python3 -c \
    "import sys,json; lines=[l for l in sys.stdin if l.startswith('{')]; d=json.loads(lines[-1]); assert d['ok'] is True, d; a=d['anchors']; assert abs(a['A_core_end_mm']-1.06)<=0.02 and abs(a['A_eq_mean_temp_c']-15.30)<=0.05 and abs(a['B_pen_cum_s']-47.84)<=0.15 and abs(a['C_core_end_mm']-0.37)<=0.02 and abs(a['C_eq_core_mm']-0.277)<=0.02, a"

EXPOSE 8080
HEALTHCHECK --interval=30s --timeout=5s --retries=3 \
  CMD python3 -c "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8080/healthz')" || exit 1
CMD ["python3", "/app/web/server.py"]
