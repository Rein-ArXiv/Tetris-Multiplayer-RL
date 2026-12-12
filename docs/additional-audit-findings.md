# 추가 검수 보고서

최종 가이드 범위 밖의 관찰 사항이다. 아래 항목은 보고만 하며 관련 동작은 수정하지 않았다.

## 1. 138차시 비동기 TLS 예제가 Boost 1.90에서 컴파일되지 않는다

**컴파일 오류를 재현했다.** Ubuntu 26.04의 GCC 15와 Boost 1.90에서 [async_wss_probe.cpp](learn/checkpoints/138-async-tls/tools/async_wss_probe.cpp)를 C++17로 컴파일하면 [async_wss_attempt.h 371행](learn/checkpoints/138-async-tls/net/async_wss_attempt.h#L371)의 `timer_.cancel(ec)`에서 인수에 맞는 함수가 없다는 오류가 난다. 이 환경의 타이머는 인수 없는 `cancel()`만 제공한다.

Boost 1.83에서는 같은 예제의 비동기 TLS 시나리오 14개가 일반 빌드와 ASan·UBSan 빌드에서 모두 통과했다. 확인한 호환성 문제는 해당 학습 예제에 한정된다. 같은 환경에서 루트의 클라이언트와 WSS 게이트웨이는 빌드됐다. 재검증할 때는 `scripts/check_learning_async_tls.py --boost <Boost 헤더 경로> --sanitize`로 대상 버전을 지정한다.

## 2. 스톨 하트비트와 랭크 입력 검증의 시간 기준이 다르다

**이론상 경계이며 장시간 실측하지 않았다.** [Session::ioThread](../net/session.cpp)는 16ms 이상 지날 때 다음 입력을 만들 수 있다. [RankedGame::observe](../server/ranked_game.h)는 초당 60틱에 여유 180틱을 허용한다. 16ms 간격이 정확히 유지되면 초당 62.5틱이므로 72초 동안 180틱 차이가 쌓인다. 실제로는 스톨 감지 대기와 루프 지연 때문에 결과가 달라진다. 틱 번호 중복을 막는 잠금은 이 시간 차이를 조절하지 않는다.

## 3. 연습 재대전에서 먼저 도착한 입력이 사라질 수 있다

**기준 커밋 `76afc9a`와 수정본의 실제 Session을 사용한 로컬 소켓 실험에서 재현했다.** 양쪽이 재시작에 동의한 뒤 새 시드, 틱 0과 1의 입력, 수신 확인용 해시를 차례로 보냈다. 수신 최댓값이 1인 것을 확인하고 `ClearInputs()`를 호출하자 `GetRemoteInput(0, mask)`가 실패했다. 화면을 포함한 실제 대전은 실험하지 않았다.

[클라이언트 재시작 경로](../src/main.cpp#L2852)는 새 시드를 감지한 다음 화면 갱신에서 [ClearInputs](../net/session.cpp#L1303)를 호출해 원격 입력을 모두 지운다. 새 라운드 입력이 시작될 때까지 한쪽 화면 갱신이 지연되면 수신 스레드가 새 시드와 첫 입력을 먼저 처리할 수 있다. 이때 첫 입력까지 지우거나 이전 라운드의 소비 기준 때문에 버리면 틱 0부터 진행할 수 없다.

검증할 때는 양쪽에서 재시작에 동의한 뒤 게스트의 화면 갱신만 카운트다운보다 오래 멈추고, 수신은 유지한 채 재개 후 첫 입력이 남아 있는지 확인한다. 일반적인 카운트다운에서는 이 순서가 나타나지 않을 수 있다.

## 4. GitHub 의존성 경고 36건

수정 커밋 `1af4f96`을 푸시할 때 GitHub가 기본 브랜치에 높음 1건, 보통 10건, 낮음 25건을 표시했다. [Dependabot 경고 목록](https://github.com/Rein-ArXiv/Tetris-Multiplayer-RL/security/dependabot)의 집계이며, 개별 경고의 실행 경로와 배포 바이너리 영향은 확인하지 않았다. 이번 수정으로 발생한 건수인지는 알 수 없다. 의존성은 변경하지 않았다.
