# 多阶段构建：先用 gcc 编译 C++ 求解库/CLI，再拷入精简 Python 运行时
FROM gcc:13-bookworm AS builder

WORKDIR /build
COPY cpp/ ./cpp/
RUN cd cpp && make clean && make lib cli

FROM python:3.12-slim-bookworm AS runtime

WORKDIR /app
# 仅拷贝构建产物与 Web 文件，镜像内不含源码编译工具链
COPY --from=builder /build/cpp/build/melt_cli /app/cpp/build/melt_cli
COPY --from=builder /build/cpp/build/libmelt.a /app/cpp/lib/libmelt.a
COPY --from=builder /build/cpp/build/libmelt.so /app/cpp/lib/libmelt.so
COPY --from=builder /build/cpp/include /app/cpp/include
COPY web/ /app/web/

ENV MELT_CLI=/app/cpp/build/melt_cli \
    PORT=8080 \
    PYTHONUNBUFFERED=1

# 运行期自检：确认 CLI 可执行
RUN $MELT_CLI --T1=40 --tCool=100 --T2=5 --targetLo=4.05 --targetHi=4.18 \
    | python3 -c "import sys,json; d=json.load(sys.stdin); assert d['qualified_cutoffs_s']==[90,210,240]"

EXPOSE 8080
HEALTHCHECK --interval=30s --timeout=5s --retries=3 \
  CMD python3 -c "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8080/healthz')" || exit 1
CMD ["python3", "/app/web/server.py"]
