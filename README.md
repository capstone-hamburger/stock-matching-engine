# Mock Stock Matching Engine

C++20으로 작성하는 모의 주식 거래 매칭 엔진 MVP의 시작 프로젝트입니다.

엔진 인스턴스 하나가 한 종목의 지정가 호가창을 관리하며, 가격-시간 우선 매칭,
부분·연속 체결, 주문 취소, 주문·호가·최근 체결가 조회를 지원합니다. 상세한 규칙과
공개 인터페이스 사용법은 [`docs/matching-engine-spec.md`](docs/matching-engine-spec.md)에
정리되어 있습니다.

다른 백엔드·프론트엔드 자료와 함께 정보 모델링, Use Case, ERD와 역할·일정을
작성할 때에는 [통합 설계용 모듈 정리](docs/module-handoff.md)를 참고하세요.
모듈별 기능·구현 상태·데이터·연동 책임과 AI 전달용 요청문을 담았습니다.

엔진의 동기 실행 구조, 내부 함수 호출 관계, 자료구조와 멀티스레드 확장 방향은
[`docs/matching-engine-architecture.md`](docs/matching-engine-architecture.md)에 정리되어 있습니다.

WebSocket 라우터는 별도 I/O 스레드에서 ERD `Order` JSON을 받고, 엔진 Worker
스레드에서 기존 `Engine::submit()`을 실행합니다. 요청·응답 형식과 스레드 경계는
[`docs/websocket-router.md`](docs/websocket-router.md)를 참고하세요.
현재가 조회는 `type: "GET_CURRENT_PRICE"` 요청으로 제공하며,
사용법은 [현재가 조회 기능](docs/current-price.md)을 참고하세요.
취소는 `type: "CANCEL_ORDER"`와 `stockId`, `orderId`, `userId`로 요청합니다.
모든 요청·응답 JSON, `type`별 의미와 오류 코드는 노션에 가져올 수 있는
[백엔드 JSON 통신 명세](docs/backend-json-api.md)에 정리되어 있습니다.
백엔드는 `SUBSCRIBE_ORDER_BOOK`으로 구독해 기본 5초마다 매수·매도 5단계 호가를 받습니다.
같은 연결에서 `UNSUBSCRIBE_ORDER_BOOK`을 보내면 `ORDER_BOOK_UNSUBSCRIBED` 확인 후 호가 수신이 멈추고 주문·조회는 계속할 수 있습니다. [구독·해제 JSON과 발행 흐름](docs/market-data-publisher.md)
초기화부터 종료까지 함수별 호출 순서와 컨텍스트 이동은
[`docs/websocket-router-flow.md`](docs/websocket-router-flow.md)에 설명되어 있습니다.

## 요구 환경

- WSL2 Linux
- C++20을 지원하는 컴파일러(GCC 10+ 또는 Clang 10+)
- CMake 3.20+
- Make
- GDB
- Git
- Boost 1.74+ (Beast, Asio, System)
- nlohmann/json 3.10+

Ubuntu/WSL에서 도구가 없다면 다음 명령으로 설치할 수 있습니다.

```bash
sudo apt update
sudo apt install -y build-essential cmake gdb git libboost-dev libboost-system-dev nlohmann-json3-dev
```

Ninja를 사용하고 싶다면 `ninja-build`를 추가로 설치하고 CMake 프리셋의 generator를
`Ninja`로 바꾸면 됩니다.

## 빌드 및 실행

```bash
cmake --preset dev
cmake --build --preset dev
./build/dev/app/matching_engine_server
```

기본 접속 주소는 `ws://127.0.0.1:9002/`, 종목은 `stockId=1001`입니다.
`Ctrl+C` 또는 `SIGTERM`으로 종료합니다. 주소·포트·종목을 바꾸려면:

```bash
./build/dev/app/matching_engine_server 0.0.0.0 9002 1001
```

기존 로컬 매칭 데모도 `./build/dev/app/matching_engine_cli`로 실행할 수 있습니다.

개발 패키지를 시스템에 설치하지 않고 `build/deps/usr`에 추출한 환경에서는
최초 설정 시 아래 경로를 지정합니다. 이후 `dev` 빌드는 CMake 캐시를 사용합니다.

```bash
cmake --preset dev -DCMAKE_PREFIX_PATH="$PWD/build/deps/usr"
```

## Docker로 실행

도구를 설치하지 않고 실행하거나 서버에 배포할 때 사용합니다.

```bash
docker build -t matching-engine .
docker run --rm -p 127.0.0.1:9002:9002 matching-engine                      # stockId=1
docker run --rm -p 127.0.0.1:9002:9002 matching-engine 0.0.0.0 9002 1001    # 주소, 포트, stockId
```

- 엔진에는 인증과 TLS가 없습니다. 포트를 외부에 공개하지 말고 백엔드와 같은 Docker 네트워크에서만 접속하게 합니다.
- `docker stop`은 `SIGTERM`을 보내므로 정상 종료됩니다. 호가창은 메모리에만 있어 재시작하면 비워지고, 백엔드가 다시 연결해 대기 주문을 재접수합니다.
- 메모리가 작은 서버에서도 빌드되도록 하나씩 컴파일합니다. 여유가 있으면 `--build-arg BUILD_JOBS=4`로 빠르게 빌드합니다.
- 테스트는 `docker build --target test .`로 같은 환경에서 실행합니다.

## 테스트

```bash
ctest --preset dev
```

엔진 단위 테스트와 실제 로컬 WebSocket 통신 통합 테스트를 실행합니다.
통합 테스트는 OS가 선택한 임시 포트를 사용합니다.

## 디렉터리 구조

```text
app/        실행 파일
cmake/      공통 CMake 설정
docs/       동작 명세와 공개 API 사용 예
engine/     매칭 엔진 라이브러리와 공개 헤더
router/     WebSocket I/O, 주문 JSON 변환, 엔진 Worker 연결
tests/      테스트 실행 파일
```

DB, 잔고 검증과 계좌 정산은 구현하지 않았습니다. WebSocket 라우터는 현재 신규
BUY/SELL 주문 접수, 미체결 잔량 취소·정정과 현재가 조회를 제공하며 인증·TLS, 기타 조회 API와 체결 알림 방송은 후속 범위입니다.

주문 정정은 `AMEND_ORDER`로 요청합니다. 수량 감소는 기존 ID와 우선순위를 유지하고,
증가분·가격 변경은 백엔드가 전달하는 `newOrderId`로 등록합니다.
요청 수량은 목표 미체결 잔량이며, 상세 계약은 [주문 정정 명세](docs/backend-json-api.md#11-주문-정정)를 참고하세요.
