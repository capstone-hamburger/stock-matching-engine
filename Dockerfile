# 매칭 엔진 서버 이미지
#
#   docker build -t matching-engine .
#   docker run --rm -p 127.0.0.1:9002:9002 matching-engine            # 종목 ID 1
#   docker run --rm -p 127.0.0.1:9002:9002 matching-engine 0.0.0.0 9002 1001
#
# 테스트까지 돌리려면: docker build --target test .

FROM ubuntu:24.04 AS build
RUN apt-get update \
    && apt-get install -y --no-install-recommends g++ make cmake libboost-dev libboost-system-dev nlohmann-json3-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
# Boost.Beast 컴파일은 메모리를 많이 쓴다. 메모리가 작은 서버에서도 빌드되도록 기본은 하나씩 컴파일한다.
ARG BUILD_JOBS=1
RUN cmake --preset release \
    && cmake --build --preset release --target matching_engine_server --parallel ${BUILD_JOBS}

FROM build AS test
RUN cmake --build --preset release --parallel ${BUILD_JOBS} && ctest --preset release

FROM ubuntu:24.04
RUN useradd --system --no-create-home --shell /usr/sbin/nologin engine
COPY --from=build /src/build/release/app/matching_engine_server /usr/local/bin/matching_engine_server
# 빌드 이미지와 실행 이미지의 라이브러리가 어긋나면 여기서 빌드를 멈춘다
RUN ! ldd /usr/local/bin/matching_engine_server | grep "not found"
USER engine
EXPOSE 9002
# 서버가 SIGTERM을 직접 처리하므로 셸을 거치지 않고 실행한다
ENTRYPOINT ["/usr/local/bin/matching_engine_server"]
# 주소, 포트, 종목 ID. 컨테이너 밖에서 접속하려면 주소가 0.0.0.0이어야 한다.
CMD ["0.0.0.0", "9002", "1"]
