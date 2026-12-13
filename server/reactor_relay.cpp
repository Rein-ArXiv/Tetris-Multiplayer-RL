#include "room_code.h"
#include "ranked_game.h"
#include "../core/ip_bucket.h"
#include <sstream>
// server/reactor_relay.cpp — 단일 reactor 루프로 도는 릴레이 (실험용 바이너리)
//
// 스레드 모델(tetris_relay)과 같은 wire 프로토콜을 구현하되, 연결마다 스레드를 두는
// 대신 한 스레드가 net::Reactor 로 모든 소켓의 준비성을 기다린다. 스레드 모델에서
// 각 루프가 하던 일은 여기서 "연결 상태 객체 + 이벤트 핸들러"가 된다.
//
//   accept 루프            → listen fd 의 readable 핸들러
//   playerConnThread       → Stage::FirstFrame 핸들러 (+ 인증은 오프로드)
//   matcher 스레드          → 큐에 두 명이 차는 순간 루프가 직접 페어링
//   queueLobbyThread       → Stage::Lobby 핸들러
//   forwarderLoop × 2      → 양쪽 Conn 의 readable 핸들러 하나씩
//
// 각 루프가 자기 소켓과 경기 상태를 단독 소유하여 해당 상태의 동기화를 줄인다 —
// 방향별 send mutex, 요약 수집 mutex, forwarder_count/disconnect_side atomic,
// 그리고 "양방향이 동시에 죽을 때 교차검증이 생략되는" 경합까지. 남은 락은 오프로드
// 워커·세션 lease·샤드 우편함·로그 등에 있다. 공유 예산/통계는 원자적으로 갱신한다.
//
// 샤딩(--loops N): 현재 매칭/룸 정책은 하나의 큐와 코드 표를 전제로 한다.
// 루프마다 독립 사본을 만들면 라우팅과 이름의 유일성 정책도 설계해야 한다.
// 이 구현은 앞단이 accept·인증·큐·룸·로비를 소유하고, 준비된 경기의 두 연결과
// 채널을 한 포워딩 샤드에 넘긴다. 샤드는 서로의 Conn/Channel을 수정하지 않는다.
// 전역 예산/통계 및 서비스·세션 관리의 공유 상태는 별도 동기화 계약을 유지한다.
// 입장과 포워딩 중 어디가 비싼지는 부하에서 측정한다. 루프 수만으로 성능을 보장하지 않는다.
//
// 앞단과 샤드는 같은 클래스다. 리스너, 목적지 샤드 목록과 오프로드 구성이 다르다.
//
// 룸 경로는 스레드 모델의 starter/exit 조건변수 배리어가 통째로 사라진다. 그 배리어는
// 두 스레드가 같은 fd 를 동시에 읽지 않게 하려고 있었는데, 소켓 소유자가 하나뿐이면
// 애초에 막을 것이 없다 — 양쪽 READY 를 관측한 그 자리에서 곧바로 포워딩으로 넘긴다.

#include "../net/framing.h"
#include "../net/reactor.h"
#include "../net/socket.h"
#include "../meta/http_client.h"
#include "ip_admission.h"
#include "log.h"
#include "match_uuid.h"
#include "offload.h"
#include "monotonic_id.h"
#include "byte_budget.h"
#include "player_session.h"
#include "timer_queue.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <new>
#include <stdexcept>

#include "match_seed.h"
#include "room_guess_budget.h"
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace relay {

// 동시 연결 상한. 스레드 모델의 512 는 자원 판단이 아니라 구조의 산물이었다 —
// 포워딩 워커 512개를 매치당 2개씩 쓰니 연결도 512에서 멎었다. 루프 모델에는
// 그 제약이 없으므로 값을 물려받을 이유도 없다.
//
// 기본값 4096 의 근거는 실측이다. 저전력 쿼드코어(8스레드) 배포 대상에서
// 60 tick/s 부하 기준 접속자당 앞단 루프 비용이 약 0.14% 코어였다 — 500명이
// 코어 하나의 68% 다. 단일 루프는 스레드 하나이므로 코어 하나가 곧 천장이고,
// 그 천장은 700명 언저리에 있다. 4096 은 거기서 더 여유를 둔 값이라 이 상한이
// 먼저 걸리는 일은 없다: 실제로 먼저 오는 것은 루프 포화이고, 그때 늘릴 것은
// 이 값이 아니라 --loops 다.
//
// 그래도 상한 자체는 남긴다. 무한대는 상한이 아니라 상한의 부재이고, fd 고갈이나
// 메모리 압박이 거절보다 나은 실패 모드인 적은 없다. 운영자가 자기 하드웨어에
// 맞춰 정할 수 있도록 --max-conns 로 노출한다.
constexpr size_t kDefaultMaxConns = 4096;
size_t           g_max_conns      = kDefaultMaxConns;

// per-IP 상한이 IPv6 주소를 묶는 접두사 길이. 근거는 net/socket.cpp 의
// tcp_peer_admission_key 주석에 있다 — 요약하면, 가입자 하나가 /64 를 통째로
// 받는 것이 표준이라 주소 단위로 세면 두 per-IP 상한이 "주소를 바꾸는 수고" 로
// 격하되고 IPv6 에서 그 수고는 사실상 0 이다. 조일 필요가 실제로 생기는 경우가
// 있어(/48·/56 을 받는 가입자) --ipv6-prefix 로 노출한다.
// fd 가 말라 accept 가 실패했을 때 리스너를 내려 두는 시간.
//
// 이 백오프가 없으면 루프가 코어를 태운다. 리스너는 레벨 트리거라(EPOLLET 없음)
// 커널 accept 큐에 대기 중인 연결이 남아 있는 한 매 poll 마다 재통지되는데,
// EMFILE 상태에서는 accept 가 그 큐를 비울 수 없으므로 "깨어난다 → 실패한다 →
// 즉시 다시 깨어난다" 가 무한 반복된다(실측: 앞단 루프가 코어 하나를 100%
// 지속 소모). 기본 --loops 1 에서는 그 루프가 포워딩도 겸하므로 진행 중인
// 매치의 지터로 바로 이어진다.
//
// 250ms 를 고른 근거는 양쪽 실패 모드다. 너무 길면 fd 가 풀린 뒤에도 정상
// 접속을 그만큼 못 받고, 너무 짧으면 스핀에 가까워져 백오프의 의미가 없다.
// 이 시간 동안 대기 중인 연결은 커널 accept 큐에 남아 있다가 재무장 후
// 처리되므로 버려지는 것이 아니다(큐가 넘치면 커널이 거절하는데, 그건 이미
// fd 가 마른 상태에서 올바른 실패 모드다).
constexpr auto   kAcceptBackoff = std::chrono::milliseconds(250);

constexpr int    kDefaultIpv6PrefixBits = 64;
int              g_ipv6_prefix_bits     = kDefaultIpv6PrefixBits;

// 보류 송신(tx)의 프로세스 전체 예산.
//
// 연결당 상한만으로는 메모리를 보장하지 못한다. 두 값이 곱해지기 때문이다 —
// 연결당 1 MiB 에 연결 4096 개면 최악이 4 GiB 다. 상한을 올릴 때마다 메모리
// 천장이 조용히 따라 오르고, --max-conns 를 만지는 운영자에게는 그 곱셈이 보이지
// 않는다. 커널이 소켓당 wmem 과 별개로 전역 tcp_mem 을 두는 이유와 같다: 연결당
// 상한은 "언제 이 상대를 밀어낼지" 를 정하고, 전역 예산은 "언제 프로세스가
// 위험한지" 를 정한다. 역할이 달라서 하나가 다른 하나를 대신하지 못한다.
//
// 예산을 넘기면 그 순간 넘긴 연결을 끊는다. 가장 많이 쌓인 연결을 골라 끊는 편이
// 더 공정하지만, 그러려면 샤드 스레드들의 표를 가로질러 훑어야 한다. 연결당
// 상한이 이미 한 연결의 몫을 좁게 묶어 두므로, 예산을 넘길 만큼 쌓는 쪽이 곧
// 원인일 가능성이 높다 — 단순한 정책으로 충분하다.
//
// 수신 버퍼(rx)는 예산에 넣지 않는다. 매 읽기마다 상한을 검사해 초과 시 연결을
// 끊으므로 최악이 이미 확정적이다(연결당 64 KiB × --max-conns). 무한정 자랄 수
// 있었던 쪽은 tx 뿐이고, 예산이 필요한 것도 그쪽이다.
constexpr size_t      kDefaultTxBudget = 64 * 1024 * 1024;
size_t                g_tx_budget      = kDefaultTxBudget;
std::atomic<size_t>   g_tx_total{0};

// 대기 중인 meta 인증 왕복의 상한.
//
// 인증은 루프 밖 워커 4개가 도는 유일한 블로킹 구간이라, 여기 줄이 서면 그
// 줄은 곧 로그인 대기 시간이다. 죽은 연결의 작업은 취소되므로(close_conn) 이
// 상한이 세는 것은 "아직 살아서 응답을 기다리는 사람" 뿐이고, 그래서 값은
// 그 사람들이 얼마나 기다려도 되는지로 정한다.
//
// 배포 대상의 meta 는 성능이 매우 제한된 보조 기기라 왕복이 수십~수백 ms 다.
// 왕복 250 ms, 동시 4개 기준으로 64번째 사람은 16번의 왕복, 약 4초를 기다린다 —
// 클라이언트의 접속 타임아웃과 같은 자릿수라, 여기까지 받아 준 사람은 실제로
// 응답을 볼 가망이 있다. 그 뒤에 오는 사람을 줄에 세우면 기다린 끝에 자기
// 클라이언트가 먼저 포기하므로, 세우는 대신 SERVER_REJECT 로 지금 사유를
// 밝히고 보낸다. 거절된 쪽은 다시 시도하면 되고, 줄은 초당 4/왕복(≈16명)씩
// 빠진다.
//
// 반대편 논거도 분명하다: 재시작 직후처럼 정상 사용자가 한꺼번에 몰리면 64를
// 넘긴 사람들이 거절을 받는다. 그래도 조용히 몇십 초를 기다리게 하는 것보다는
// 낫고(클라이언트가 "잠시 후 다시" 를 띄울 수 있다), meta 가 더 빠른 환경에
// 있는 운영자는 --max-pending-auth 로 올릴 수 있다. 워커 수를 대신 늘리지
// 않은 이유는 그쪽이 보조 기기에 동시 요청을 더 밀어 넣어 왕복 자체를 느리게
// 만들기 때문이다.
constexpr size_t      kDefaultMaxPendingAuth = 64;
bool                  g_loopback_only = false;
bool                  g_gateway_ip = false;
size_t                g_max_pending_auth     = kDefaultMaxPendingAuth;

// ── 관측 ─────────────────────────────────────────────────────────────────────
// 관측할 수 없는 예산은 운영도 검증도 못 한다. 실제로 그랬다: tx 예산을 도입한
// 직후 회귀 테스트를 쓰려 했는데, 바깥에서 보이는 것이 "접속이 되는가" 뿐이라
// 반납 회계를 통째로 없앤 바이너리가 테스트를 그대로 통과했다. 예산이 바닥나도
// accept 는 계속 되고 막히는 것은 버퍼링뿐이라 증상이 밖으로 안 나오기 때문이다.
//
// 그래서 카운터를 프로세스 전역으로 두고 주기적으로 한 줄에 찍는다. 전역인
// 이유는 샤드 때문이다 — 루프마다 자기 표만 세면 포워딩으로 넘어간 연결이
// 앞단의 수에서 사라져, 어느 줄도 프로세스의 실제 상태를 말하지 못한다.
std::atomic<size_t>   g_conn_count{0};   // 현재 동시 연결 (프로세스 전체)
std::atomic<size_t>   g_match_count{0};  // 현재 활성 매치 (프로세스 전체)
std::atomic<size_t>   g_tx_peak{0};      // tx 사용량의 최고 수위 (예산 여유 판단용)

// 거절 카운터 — 사유별로 나눠야 "무엇이 먼저 걸리는가" 를 말할 수 있다.
// 합계만 있으면 상한을 어느 쪽으로 올려야 하는지 알 수 없다.
std::atomic<uint64_t> g_reject_conn_cap{0};
std::atomic<uint64_t> g_reject_ip_session{0};
std::atomic<uint64_t> g_reject_ip_handshake{0};
std::atomic<uint64_t> g_reject_tx_budget{0};
std::atomic<uint64_t> g_reject_auth_backlog{0};
// fd 고갈로 accept 를 멈춘 횟수. 다른 거절과 성격이 다르다 — 상한 정책이
// 아니라 OS 한계에 부딪힌 것이라, 0 이 아니면 LimitNOFILE 을 올려야 한다.
std::atomic<uint64_t> g_reject_out_of_fds{0};
std::atomic<uint64_t> g_reject_room_guess{0};
std::atomic<uint64_t> g_reject_queue_noshow{0};

// 상태 한 줄의 주기.
//
// 10초를 고른 근거는 양쪽 실패 모드다.
//   · 너무 길면(60초+) 정작 필요한 순간에 해상도가 없다. tx 예산 누수나 상한
//     충돌은 몇 초 만에 상태가 바뀌고, 문의 대응은 "그 시각" 에서 출발한다.
//     한 라운드가 10초 남짓인 회귀 테스트도 60초 주기로는 표본을 못 얻는다.
//   · 너무 짧으면(1초) 로그가 다른 모든 줄을 덮는다. 이 릴레이의 나머지 로그는
//     연결 수명당 몇 줄뿐이라, 초당 한 줄이면 한산한 서버의 로그가 사실상
//     상태 줄만 남는다.
// 10초는 하루 8,640줄 — 접속·매치 로그와 같은 자릿수라 어느 쪽도 덮지 않고,
// 저전력 쿼드코어에서 10초에 한 번의 문자열 조립은 측정 대상이 아니다.
// 조사·테스트용으로 --stats-interval-sec 로 조절할 수 있고 0 이면 끈다.
constexpr int         kDefaultStatsIntervalSec = 10;
int                   g_stats_interval_sec     = kDefaultStatsIntervalSec;

// 포워딩 중 유휴 만기. 운영값은 15초이고 스레드 모델과 같은 값이다.
//
// 상수가 아니라 변수인 이유는 하나뿐이다: 이 만기에 걸려 있는 두 동작 — 백프레셔로
// 멈춰 세운 연결의 재무장, 그리고 양쪽이 서로를 멈춰 세운 페어의 회수(34b5b11) —
// 은 밖에서 재려면 만기가 실제로 지나가는 것을 봐야 하는데, 15초에 묶인 테스트는
// 한 계약당 30초 넘게 벽시계를 먹는다. 그 값이면 회귀 테스트가 CI 에 들어가지
// 못하고, 못 들어가면 결함은 다음에 또 돌아온다 — MEMORY 에 HIGH DoS 로 적힌
// 그 결함의 방어선이 실제로 무커버리지였다. --stats-interval-sec 이 같은 이유로
// 이미 조절 가능하다.
//
// 프로세스 기동 때 한 번 정하고 그 뒤로는 읽기만 하므로 루프 스레드들이 공유해도
// 경합이 없다. 첫 프레임 만기(5초)는 이런 사정이 없어 constexpr 그대로 둔다.
//
// 로비 만기도 같은 이유로 움직인다. 예전에는 그럴 사정이 없어 30초 상수였는데,
// 매칭 뒤 READY 를 끝내 안 보낸 쪽에 값을 매기는 예산(LobbyNoShowBudget)이 이 만기에
// 걸리면서 사정이 생겼다. 30초에 묶여 있으면 예산 하나를 소진시키는 데만 벙시계
// 3분이 들어 회귀 테스트가 CI 에 못 들어가고, 못 들어간 방어선은 조용히 무력해진다 —
// 이 예산이 실제로 그랬다. 추가 검수에서 "한 쪽만, 그것도 보통 피해자를 청구한다"
// 는 결함이 발견됐고, 그것을 잡을 테스트가 없었던 이유가 바로 이 30초였다.
constexpr int         kDefaultIdleTimeoutSec   = 15;
int                   g_idle_timeout_sec       = kDefaultIdleTimeoutSec;
constexpr int         kDefaultLobbyTimeoutSec  = 30;
int                   g_lobby_timeout_sec      = kDefaultLobbyTimeoutSec;

namespace {

using Clock     = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

// 스레드 모델과 같은 값을 쓴다 — 두 바이너리의 동작이 갈리지 않게.
constexpr auto   kFirstFrameTimeout = std::chrono::seconds(5);
// 포워딩 유휴 만기와 로비 만기가 기동 인자로 움직인다. 근거는 위
// g_idle_timeout_sec 선언에 적었다.
inline std::chrono::seconds idle_timeout() {
    return std::chrono::seconds(g_idle_timeout_sec);
}
inline std::chrono::seconds lobby_timeout() {
    return std::chrono::seconds(g_lobby_timeout_sec);
}
constexpr size_t kMaxBytesPerSecond = 64 * 1024;
constexpr size_t kMaxLobbyBufBytes  = 64 * 1024;
// per-IP 상한(핸드셰이크/세션)은 server/ip_admission.h 가 스레드 모델과 공통으로
// 정의한다. 표가 프로세스 전역이라 샤드 스레드가 인계받은 연결을 닫아도 앞단이
// 센 수가 함께 줄어든다 — 루프마다 표를 두면 인계 후 반납이 엉뚱한 표로 간다.
// 보류 송신이 이만큼 쌓이면 그 소켓으로 흘려보내는 쪽의 읽기를 멈춘다(backpressure).
// 스레드 모델은 tcp_send_all 이 최대 5초 잠들며 버텼지만, 루프는 잠들 수 없으므로
// 상대가 안 읽으면 읽기를 멈춰 메모리를 지킨다.
// 읽기 중지/재개 문턱은 운영 정책이다. 채팅·버스트·커널 버퍼도 영향을 주므로
// 특정 대기 바이트 수를 모든 연결의 동일한 정체 시간으로 환산하지 않는다.
constexpr size_t kSendHighWater     = 64 * 1024;
constexpr size_t kSendLowWater      = 32 * 1024;  // 재개는 더 낮은 수위에서 한다
// 그리고 하드 상한. 일시정지는 최선의 노력일 뿐 보장이 아니다 — 흘려보내는 쪽이
// 아예 없거나(룸에 혼자 남아 서버가 직접 쓰는 경우) 상대가 영영 안 읽으면 tx 는
// 계속 자란다. 상한 없는 버퍼는 상한이 아니므로 여기서 연결을 끊는다.
constexpr size_t kSendHardCap       = 256 * 1024;

// 수락 소켓에 요청할 SO_SNDBUF 크기. 실제 값과 TCP 버퍼 동작은 OS/설정에
// 따라 달라진다. Linux의 getsockopt 값은 bookkeeping을 포함해 요청값보다
// 커질 수 있다. 같은 요청값이 플랫폼별 정체 시점을 같게 만들지는 않는다.
// 이 공간과 유저스페이스 tx의 논리적 바이트 예산은 별도로 관측한다.
constexpr int    kKernelSndBufBytes = 64 * 1024;
// 레이트 상한을 토큰 버킷으로 센다. 초당 kMaxBytesPerSecond 만큼 토큰이 차고,
// 최대 kRateBurstBytes 까지 쌓인다.
//
// 처음에는 "재개 후 3초간 면제" 라는 시간 창이었다. 멈춰 있는 동안 상대의 버퍼에
// 쌓인 적체는 우리가 안 읽어서 생긴 것이지 상대가 규정을 넘긴 게 아니라는 논리는
// 맞았지만, 면제를 재개 시각에 묶은 것이 틀렸다 — 면제가 재개할 때마다 갱신되는데
// 재개는 tx 가 low-water 이하로 떨어질 때 일어난다. pause 와 resume 을
// 반복시키면 이전 창이 만료되기 전에 새 창이 걸려 상한이 영영 적용되지 않는다.
// 실측(Windows): pause 를 한 번 성립시킨 뒤 상대가 빠르게 빼내게 하자 3.7초 동안
// 42 MB, 초당 11 MiB — 상한의 172배가 무제한으로 통과했다.
//
// 버킷에는 그 갱신 구멍이 없다. 다만 도입 당시의 설명 — "멈춰 있는 동안에도 토큰이
// 차니까 재개 시점의 적체는 그 토큰으로 지불된다" — 은 틀렸다. 아래 천장이 그 몫을
// 잘라내기 때문이다(pause 가 천장 시간보다 길면 적체가 천장을 넘는다). 그래서 지금은
// 멈춰 있는 동안 버킷 시계를 아예 세우고(pause_peer_read), 그 구간의 몫은 재개할 때
// pause_credit 으로 천장과 무관하게 따로 지급한다. 두 몫이 같은 시간을 두 번 세지
// 않도록 시계를 세우는 것이 짝이다.
//
// 버스트 한도는 그래서 "정상 운영 중 쉬고 있던 연결이 한 번에 몰아 보낼 수 있는 양"
// 하나만 뜻한다. 게임 프레임이 ≈1KiB/s 이므로 16초분(1 MiB)이면 정상 트래픽의 어떤
// 요동도 덮는다.
//
// 예전 주석은 이 값을 "유휴 만기가 15초라 그보다 긴 pause 는 있을 수 없다" 로
// 정당화했는데, 그 명제는 거짓이었다 — 34b5b11 이 넣은 on_timeout 의 재무장 갈래가
// 한쪽만 pause 인 연결을, 그를 풀어 줄 상대가 살아 있는 한 무기한 살려 둔다(그것이
// 그 커밋이 지키려던 계약이다). 실측(2026-08-23 Linux, 수정 전 바이너리): 상한의
// 98% 로 보내는 송신자를 30초·45초 멈춰 세우는 동안 close 는 0건이었고, 재개하는
// 순간 적체(A 의 Send-Q 만 세어 1.2 MiB·2.2 MiB)가 이 천장을 넘겨 **규정을 지킨
// 송신자** 가 50 ms 만에 "byte rate 초과" 로 끊겼다.
//
// 그래서 이 천장은 이제 pause 논거를 지지 않는다. 멈춰 있던 구간의 몫은 전적으로
// pause_credit 이 지불하고(그쪽은 천장이 없다), 이 값은 "쉬고 있던 연결이 한 번에
// 몰아 보낼 수 있는 양" 만 정한다. 그 크기를 바꿔도 [B] 는 되살아나지 않는다 —
// 다만 아래 kMaxPauseDuration 이 이 값에서 유도되므로 함께 움직인다.
constexpr size_t kRateBurstBytes = 16 * kMaxBytesPerSecond;   // ≈16초분

// 백프레셔로 한 연결을 멈춰 세워 둘 수 있는 최대 시간.
//
// 이 상한이 [B] 를 고치는 것은 아니다 — 그건 pause_credit 이 한다. 이 상한이 막는
// 것은 회수되지 않는 매치다: 한쪽만 pause 인 연결은 위 재무장 갈래 덕에 무기한
// 살아남아, 아무도 걷어가지 않는 매치가 fd 2개 + per-IP 세션 슬롯 2개 + 매치 1개를
// 붙들고 있는다(실측: 45초 동안 close 0건이었고, 끝낸 것은 만기가 아니라 테스트였다).
// 유휴 만기가 "15초간 아무것도 안 보내면 끊는다" 라면 이것은 그 반대 방향 짝 —
// "16초간 자기 큐에서 아무것도 안 빼내면 끊는다" — 이다.
//
// 값은 임의로 고르지 않고 버스트 한도에서 유도한다. 상한 안에서 보내는 송신자를 N초
// 멈춰 세우면 그 구간의 빚은 최대 N × kMaxBytesPerSecond 이므로, N 을
// kRateBurstBytes / kMaxBytesPerSecond 로 잡으면 "한 번의 관측 불가능한 pause 가
// 만드는 빚" 이 버스트 한도 한 개와 같은 크기로 묶인다. 두 상수를 나눗셈으로 묶어
// 두면 한도를 만지는 사람이 이 값을 함께 옮기지 않아 그 관계가 깨지는 일이 없다.
//
// 닫는 것은 **멈춰 세워진 송신자가 아니라 자기 큐를 안 빼내는 상대** 다. 피해자를
// 닫으면 34b5b11 이 지킨 계약("느리게 읽는 상대 때문에 정상 송신자가 끊기면 안
// 된다")이 그대로 깨진다. 판정에 쓰는 시계는 상대의 tx_drained_at 이라, 상대가 자기
// tx 에서 한 바이트라도 빼내면 그 순간 0 으로 돌아간다 — 걸리는 것은 정확히 "그
// 시간 동안 우리 쪽에서 관측 가능한 배수가 0 이었던" 상대뿐이다.
//
// 한계도 분명히 적어 둔다: 우리가 볼 수 있는 배수는 "상대가 자기 수신 창을 열어 줘
// 우리 커널 송신 버퍼가 비는 것" 뿐이다. 상대가 읽어도 TCP 가 창 갱신을 보내지
// 않으면(실리 윈도 회피 문턱: min(rcvbuf/2, 2×MSS)) 우리에게는 0 바이트와 구분되지
// 않는다. loopback 은 MSS 가 65 KB 라 이 문턱이 100 KB 대로 뛰어, 32 KiB 씩 3초마다
// 빼내는 클라이언트도 상한에 걸렸다(실측). 실제 링크에서는 MSS 1460 이라 문턱이
// 약 2.9 KB 이므로, 16초 동안 3 KB 도 못 빼내는 = 200 B/s 도 안 되는 상대만 걸린다.
// 이미 high-water(64 KiB, 게임 트래픽으로 1분치)를 넘겨 밀린 뒤라는 점과 합치면
// 그건 경기가 성립하지 않는 상태다. 참고로 그 loopback 시나리오에서 수정 전
// 바이너리는 같은 매치를 어차피 끊었다 — 다만 안 읽는 쪽이 아니라 규정을 지킨
// 송신자를 "byte rate 초과" 로 끊었다.
constexpr auto   kMaxPauseDuration =
    std::chrono::seconds(kRateBurstBytes / kMaxBytesPerSecond);   // 16초

static_assert(std::atomic<bool>::is_always_lock_free,
              "signal handler requires lock-free atomic<bool>");
std::atomic<bool> g_running{true};

void on_signal(int) { g_running.store(false); }

// ── MATCH_SUMMARY (고정 21바이트) ────────────────────────────────────────────
struct Summary {
    uint8_t  won;
    uint32_t my_score, my_lines, opp_score, opp_lines, duration_s;
};

bool parse_summary(const uint8_t* p, size_t n, Summary& out) {
    if (n != 21) return false;
    out.won        = p[0];
    out.my_score   = net::le_read_u32(p + 1);
    out.my_lines   = net::le_read_u32(p + 5);
    out.opp_score  = net::le_read_u32(p + 9);
    out.opp_lines  = net::le_read_u32(p + 13);
    out.duration_s = net::le_read_u32(p + 17);
    return true;
}

std::vector<uint8_t> build_match_result(int32_t before, int32_t after, int32_t delta, net::ResultStatus status = net::ResultStatus::Unknown) {
    std::vector<uint8_t> pl;
    pl.reserve(12);
    net::le_write_u32(pl, (uint32_t)before);
    net::le_write_u32(pl, (uint32_t)after);
    net::le_write_u32(pl, (uint32_t)delta);
    pl.push_back(static_cast<uint8_t>(status));
    return net::build_frame(net::MsgType::MATCH_RESULT, pl);
}

std::string extract_token(const std::vector<uint8_t>& pl, size_t off) {
    if (pl.size() < off + 1) return {};
    const uint8_t n = pl[off];
    if (n == 0 || pl.size() < off + 1u + n) return {};
    return std::string(pl.begin() + off + 1, pl.begin() + off + 1 + n);
}

// ── 거절 사유 통지 ───────────────────────────────────────────────────────────
// 상한에 걸린 연결을 그냥 close 하면 사용자에게는 원인 모를 끊김이다. 닫기
// 직전에 SERVER_REJECT 를 밀어 넣어 클라이언트가 "서버 만원" 같은 문구를 띄울
// 수 있게 한다. 구버전 호환성은 net/framing.h 의 SERVER_REJECT 주석 참고.
std::vector<uint8_t> build_reject(net::RejectReason reason, const char* text) {
    const size_t n = text ? std::min<size_t>(std::strlen(text), 255) : 0;
    std::vector<uint8_t> pl;
    pl.reserve(2 + n);
    pl.push_back(static_cast<uint8_t>(reason));
    pl.push_back(static_cast<uint8_t>(n));
    pl.insert(pl.end(), text, text + n);
    return net::build_frame(net::MsgType::SERVER_REJECT, pl);
}

// 아직 Conn 이 되지 못한 소켓(accept 직후 거절)용.
//
// 전달은 보장이 아니라 최선의 노력이다. close 시점에 아직 안 읽은 수신
// 데이터가 남아 있으면 커널은 FIN 대신 RST 를 보내고, 그러면 방금 큐에 넣은
// 바이트도 함께 버려진다. 갓 accept 한 소켓에는 클라이언트가 connect 와 함께
// 보낸 첫 프레임이 이미 도착해 있을 수 있으므로, 닫기 전에 수신 큐를 한 번
// 비워 그 창을 좁힌다 — 없애지는 못한다(비운 직후에도 데이터는 도착할 수
// 있다). 그래서 클라이언트는 이 프레임이 없는 경우에도 기존의 일반 문구로
// 물러설 수 있어야 한다.
void reject_socket(net::TcpSocket& s, net::RejectReason reason, const char* text) {
    const auto fr = build_reject(reason, text);
    size_t sent = 0;
    net::tcp_send_some(s, fr.data(), fr.size(), sent);
    std::vector<uint8_t> drain;
    net::tcp_recv_some(s, drain);
    net::tcp_close(s);
}

// ── 룸 코드 ──────────────────────────────────────────────────────────────────
// 헷갈리는 글자(I, O, 0, 1)를 뺀 알파벳 — 사람이 불러 주고 받아 적는 코드다.
constexpr size_t kCodeLen = relay::kRoomCodeLength;
constexpr auto   kRoomGuestWait  = std::chrono::minutes(15);  // 개설 후 게스트 무입장
constexpr auto   kRoomReadyWait  = std::chrono::seconds(60);  // 입장 후 READY 미확정

// ROOM_INFO status
constexpr uint8_t kStatusWaiting  = 0;
constexpr uint8_t kStatusFull     = 1;
constexpr uint8_t kStatusNotFound = 2;
constexpr uint8_t kStatusGoneFull = 3;

// ── 연결 상태 ────────────────────────────────────────────────────────────────
struct Channel;
struct Room;

enum class Stage { FirstFrame, Auth, Queued, Room, Lobby, Forward, Dead };
// Graceful peer-loss notification has a finite local drain budget.
constexpr auto kFinalNoticeDrain = std::chrono::seconds(2);

// 첫 프레임이 정한 진로. 인증이 끝난 뒤 어디로 보낼지 기억해 둔다.
enum class Intent { Queue, RoomCreate, RoomJoin };

struct Conn {
    net::TcpSocket sock;
    net::NativeSocket fd = net::kInvalidSocket;
    uint32_t id = 0;
    Stage    stage = Stage::FirstFrame;

    std::vector<uint8_t> rx;   // 수신 누적(프레임 경계 파싱 전)
    std::vector<uint8_t> tx;   // 보류 송신(쓰기 준비성 대기)
    bool     want_write = false;
    bool     drain_then_close = false; // no more reads/appends; finish queued bytes or deadline
    bool     read_paused = false;   // 상대의 tx 가 차서 읽기를 멈춘 상태
    // 지금의 pause 가 시작된 시각. read_paused 인 동안에만 뜻이 있고, 멈춰 세우는
    // 순간에만 찍는다 — 재개할 때 "우리가 얼마나 오래 귀를 닫고 있었나" 를 여기서만
    // 알 수 있고, 그 길이가 그대로 pause 예산이 된다.
    TimePoint paused_since{};
    // 이 연결이 자기 tx 에서 마지막으로 한 바이트라도 빼낸 시각(on_writable).
    // pause 상한이 재는 것은 "멈춰 있는 쪽이 얼마나 참았나" 가 아니라 "멈춰 세운
    // 쪽이 얼마나 오래 아무것도 안 빼냈나" 이므로, 예산의 시계와 별개로 둔다.
    // 하나로 합치면 배수가 곧 재개인 정상 경로에서 예산이 언제나 0 이 된다.
    TimePoint tx_drained_at{};

    // per-IP 입장 슬롯. handshake 는 인증이 끝나는 순간(after_auth) 놓아주고,
    // session 은 이 Conn 이 죽을 때까지 붙들고 있는다.
    std::shared_ptr<IpAdmission> handshake_slot;
    std::shared_ptr<IpAdmission> session_slot;

    // accept 때 확정한 출발지 주소. 룸 코드 오답 예산이 IP 단위라 필요하다.
    // 소켓에서 매번 다시 묻지 않는 이유는, 닫히는 중인 소켓에서는 못 얻기
    // 때문이다 — 정작 값을 매겨야 할 순간에 키가 비어 버린다.
    std::string ip;

    // 오프로드에 던져 둔 인증 작업의 취소 깃발. Conn 이 사라진 뒤에도 워커가
    // 읽어야 하므로 Conn 이 아니라 shared_ptr 안에 산다. 세우는 쪽은 루프
    // 스레드(close_conn), 읽는 쪽은 워커 스레드라서 atomic 이다.
    std::shared_ptr<std::atomic<bool>> auth_cancel;

    // 서버 전용 프레임 위조를 이미 한 번 로그로 남겼는가 (연결당 한 줄).
    bool warned_server_only = false;

    // 인증 결과
    int64_t     player_id = 0;
    int         elo = 0;
    std::string username, token, icon{"default"};
    std::shared_ptr<PlayerSessionLease> lease;

    // 첫 프레임이 정한 진로 (인증 후 분기)
    Intent      intent = Intent::Queue;
    std::string join_code;

    // 룸
    Room* room = nullptr;
    bool  is_host = false;

    // 매치
    Channel* ch = nullptr;
    bool     is_a = false;
    bool     ready = false;

    // 전달 한도
    TimePoint last_activity{};
    // 토큰 버킷: 남은 토큰과 마지막 충전 시각. rate_carry 는 밀리초 단위로 계산한
    // 충전에서 남는 바이트 미만 잔여(1000분의 몇 바이트)를 다음 회차로 넘기는
    // 자리다 — 없으면 읽기가 촘촘할수록 실효 충전률이 상한보다 조금씩 낮아진다.
    TimePoint rate_refilled_at{};
    size_t    rate_tokens = kRateBurstBytes;
    int       rate_carry  = 0;      // 0..999, (경과 ms × 상한) 의 1000 나머지
    // 백프레셔가 만든 적체를 갚는 일회성 예산. 재개할 때 그 pause 의 길이로
    // 확정된다(자세한 근거는 grant_pause_credit).
    size_t    pause_credit = 0;
};

struct Channel {
    uint32_t    match_id = 0;
    std::string match_uuid;
    uint64_t    seed = 0;
    bool        ranked = false;
    bool        started = false;
    std::unique_ptr<relay::RankedGame> verified;
    net::ResultStatus result_status = net::ResultStatus::Unknown;

    Conn* a = nullptr;   // HOST — 죽으면 nullptr
    Conn* b = nullptr;   // GUEST

    int64_t a_id = 0, b_id = 0;
    int     a_elo = 0, b_elo = 0;
    std::shared_ptr<PlayerSessionLease> a_lease, b_lease;

    std::optional<Summary> sumA, sumB;
    bool summary_handled = false;
    bool finalize_inflight = false;
    bool delivering_result = false; // queue_send failure can re-enter close_conn
    // 상대가 사라졌는데 결과 저장이 아직 도는 중이라 살아남은 쪽을 못 닫은 상태.
    // 결과 프레임을 보낸 뒤에 닫아야 하므로 continuation 이 이 표시를 보고 마무리한다.
    bool close_survivor_pending = false;
    int  disconnect_side = 0;  // 1=A, 2=B, 0=미상
};

struct Room {
    std::string code;
    Conn* host  = nullptr;
    Conn* guest = nullptr;
};

// ── 루프 ─────────────────────────────────────────────────────────────────────
class RelayLoop {
public:
    RelayLoop(meta::client::MetaClient* meta, std::string meta_note)
        : meta_(meta), meta_note_(std::move(meta_note))
    {

    }

    ~RelayLoop() {
        // An exception can bypass run's normal continuation/connection drain.
        // Finish worker reads/wakes first, then cancel and reap reactor I/O while
        // the sockets and connection tokens are still alive.
        if (offload_) offload_->shutdown();
        reactor_.reset();
    }

    bool init(uint16_t port) {
        reactor_ = net::Reactor::create();
        if (!reactor_) {
            RLOG_ERROR("[relay] reactor 생성 실패");
            return false;
        }
        offload_ = std::make_unique<Offload>(4, [this] { reactor_->wake(); });

        listen_ = net::tcp_listen(port, 64, g_loopback_only);
        if (!listen_.valid()) {
            RLOG_ERROR("[relay] port " << port << " listen 실패");
            return false;
        }
        if (!net::tcp_set_nonblocking(listen_)) {
            RLOG_ERROR("[relay] listen nonblocking setup failed");
            net::tcp_close(listen_);
            listen_ = {};
            return false;
        }
        if (!reactor_->add(listen_.fd(), net::kRead, &listen_token_)) {
            RLOG_ERROR("[relay] listen fd 등록 실패");
            return false;
        }
        is_front_ = true;   // 상태 줄은 앞단 하나만 찍는다 (카운터가 전역이라 그걸로 충분하다)
        RLOG_INFO("[relay] reactor listening on 0.0.0.0:" << port);
        RLOG_INFO("[relay] " << meta_note_);
        return true;
    }

    // 포워딩 전담 샤드 — 리스너가 없다. 넘겨받은 매치만 돌린다.
    bool init_shard(size_t index) {
        shard_index_ = index;
        reactor_ = net::Reactor::create();
        if (!reactor_) {
            RLOG_ERROR("[relay] shard " << index << " reactor 생성 실패");
            return false;
        }
        offload_ = std::make_unique<Offload>(2, [this] { reactor_->wake(); });
        return true;
    }

    // 앞단이 포워딩을 넘길 샤드 목록. 비어 있으면 앞단이 직접 전달한다(단일 루프).
    void set_shards(std::vector<RelayLoop*> shards) { shards_ = std::move(shards); }

    // 이 백엔드에서 매치를 다른 루프로 넘길 수 있는가(IOCP 는 불가 — reactor.h 참조).
    bool can_shard() const { return reactor_ && reactor_->can_migrate_sockets(); }

    // 성공 때만 소유권을 소비한다. 거절/할당 실패면 호출자의 세 객체를 보존한다.
    // mutex가 상태를 공개하며 wake는 대기 단축용이다. 실제 등록은 샤드가 수행한다.
    bool hand_off(std::unique_ptr<Conn>& a, std::unique_ptr<Conn>& b,
                  std::unique_ptr<Channel>& ch) {
        if (!a || !b || !ch) return false;
        {
            std::lock_guard<std::mutex> lk(inbox_mu_);
            if (!inbox_accepting_ || inbox_.size() >= kMaxPendingHandoffs) return false;
            // 새 칸 확보가 실패해도 아직 호출자의 소유권은 건드리지 않았다.
            try { inbox_.emplace_back(); }
            catch (const std::bad_alloc&) { return false; }
            catch (const std::length_error&) { return false; }
            auto& slot = inbox_.back();
            slot.a = std::move(a);
            slot.b = std::move(b);
            slot.ch = std::move(ch);
        }
        reactor_->wake();
        return true;
    }

    void run() {
        std::vector<net::Event>   events;
        std::vector<void*>        expired;
        std::vector<Offload::Cont> conts;

        while (g_running.load()) {
            const TimePoint now = Clock::now();
            resume_accept_if_due(now);
            int timeout = timers_.timeout_ms(now);
            if (timeout < 0 || timeout > 500) timeout = 500;  // 종료 플래그 확인 주기
            // 리스너를 내려 둔 동안에는 재무장 시점을 넘겨 자지 않는다. 넘겨 자면
            // 백오프가 실제로는 최대 500ms 로 늘어나고, 그만큼 정상 접속도 늦어진다.
            if (accept_paused_) {
                const int left_ms = TimerQueue::wait_ms_until(now, accept_rearm_at_);
                if (left_ms < timeout) timeout = left_ms;
            }

            const int n = reactor_->poll(events, timeout);
            if (n < 0) {
                RLOG_ERROR("[relay] poll 오류 — 종료");
                g_running.store(false); // 한 루프 실패도 나머지 루프의 join을 끝내야 한다.
                break;
            }

            // 0) 앞단이 넘긴 매치를 이 루프의 소유로 받아들인다
            drain_inbox();

            // 1) 오프로드 완료분을 루프 스레드에서 실행 (소켓 I/O 단일 스레드 유지)
            conts.clear();
            offload_->drain(conts);
            if (const auto failures = offload_->take_wake_errors())
                RLOG_WARN("[relay] wake 예외 " << failures << "건 — 주기적 회수로 처리");
            for (auto& c : conts) c();

            // 2) I/O 이벤트
            for (const auto& ev : events) {
                if (ev.token == &listen_token_) { on_accept(); continue; }
                Conn* c = static_cast<Conn*>(ev.token);
                if (!alive(c)) continue;          // 이번 배치에서 이미 죽은 연결
                if (ev.writable) on_writable(c);
                if (!alive(c)) continue;
                if (ev.readable || ev.error) on_readable(c, ev.error);
            }

            // 3) 만기
            expired.clear();
            timers_.expired(Clock::now(), expired);
            for (void* t : expired) {
                Conn* c = static_cast<Conn*>(t);
                if (!alive(c)) continue;
                on_timeout(c);
            }

            sweep();
            if (is_front_) maybe_emit_stats(Clock::now());
        }

        shutdown();
    }

private:
    // ── 샤드 인계 ────────────────────────────────────────────────────────────
    struct Handoff {
        std::unique_ptr<Conn>    a, b;
        std::unique_ptr<Channel> ch;
    };

    void drain_inbox() {
        std::vector<Handoff> batch;
        {
            std::lock_guard<std::mutex> lk(inbox_mu_);
            if (inbox_.empty()) return;
            batch.swap(inbox_);
        }
        for (auto& h : batch) {
            Conn* a = h.a.get();
            Conn* b = h.b.get();
            Channel* ch = h.ch.get();
            channels_[ch->match_id] = std::move(h.ch);
            conns_[a] = std::move(h.a);
            conns_[b] = std::move(h.b);
            // fd 자체는 프로세스 전역이지만 관심 등록은 루프마다 따로다. 관심은
            // 반드시 지금 상태에서 다시 계산해야 한다 — kRead 로 못 박으면 룸
            // 단계에서 백프레셔로 멈춰 세워진 채 넘어온 연결이 "기록상 멈춰 있는데
            // 실제로는 읽는" 상태가 돼, pause 시계가 인계 전 시각에 굳은 채 상한
            // 판정이 엉뚱한 쪽을 지목한다. 보류 송신이 있는데 kWrite 를 빠뜨리면
            // arm_write 의 조기 반환 때문에 다시는 쓰기 준비성을 못 받는다.
            const unsigned ia = (a->read_paused ? 0u : net::kRead) |
                                (a->want_write  ? net::kWrite : 0u);
            const unsigned ib = (b->read_paused ? 0u : net::kRead) |
                                (b->want_write  ? net::kWrite : 0u);
            if (!reactor_->add(a->fd, ia, a) ||
                !reactor_->add(b->fd, ib, b)) {
                abort_unstarted_match(ch, "샤드 등록 실패");
                continue;
            }
            RLOG_DEBUG("[shard " << shard_index_ << "] match=" << ch->match_id
                       << " uuid=" << ch->match_uuid << " 인계 받음");
            begin_forwarding(ch);
        }
    }

    // 인프라 실패를 플레이어의 경기 결과로 저장하지 않는다.
    void abort_unstarted_match(Channel* ch, const char* why) {
        Conn* a = ch->a; Conn* b = ch->b;
        ch->summary_handled = true;
        close_conn(a, why);
        close_conn(b, why);
    }

    // ── 주기 상태 ────────────────────────────────────────────────────────────
    // 동시 연결·tx 예산·거절 사유별 카운터·활성 매치를 한 줄로 낸다. 이 줄이
    // 없으면 예산 누수를 바깥에서 잴 방법이 없고, 없는 동안 실제로 반납 회계를
    // 제거한 바이너리가 테스트를 통과했다.
    void maybe_emit_stats(TimePoint now) {
        if (g_stats_interval_sec <= 0) return;
        // 기본값(epoch)은 "아직 한 번도 안 찍었다" 는 뜻 — 기동 직후 기준선을
        // 한 줄 남기고 시작한다. 그래야 첫 주기가 지나기 전에 죽은 프로세스도
        // 최소한 출발점은 말한다.
        if (next_stats_.time_since_epoch().count() != 0 && now < next_stats_) return;
        next_stats_ = now + std::chrono::seconds(g_stats_interval_sec);
        RLOG_INFO("[stats] conns=" << g_conn_count.load(std::memory_order_relaxed)
                  << "/" << g_max_conns
                  << " matches=" << g_match_count.load(std::memory_order_relaxed)
                  << " tx=" << g_tx_total.load(std::memory_order_relaxed)
                  << "/" << g_tx_budget
                  << " tx_peak=" << g_tx_peak.load(std::memory_order_relaxed)
                  << " reject_conn_cap="
                  << g_reject_conn_cap.load(std::memory_order_relaxed)
                  << " reject_ip_session="
                  << g_reject_ip_session.load(std::memory_order_relaxed)
                  << " reject_ip_handshake="
                  << g_reject_ip_handshake.load(std::memory_order_relaxed)
                  << " reject_tx_budget="
                  << g_reject_tx_budget.load(std::memory_order_relaxed)
                  // 인증 대기 줄은 밖에서 볼 방법이 이것뿐이다. 이 수가 늘고
                  // 있으면 늦은 것은 릴레이가 아니라 meta 다.
                  << " pending_auth=" << pending_auth_.size()
                  << "/" << g_max_pending_auth
                  << " reject_auth_backlog="
                  << g_reject_auth_backlog.load(std::memory_order_relaxed)
                  << " out_of_fds="
                  << g_reject_out_of_fds.load(std::memory_order_relaxed)
                  << " reject_room_guess="
                  << g_reject_room_guess.load(std::memory_order_relaxed)
                  << " reject_queue_noshow="
                  << g_reject_queue_noshow.load(std::memory_order_relaxed));
    }

    // ── 수명 관리 ────────────────────────────────────────────────────────────
    bool alive(Conn* c) const {
        auto it = conns_.find(c);
        return it != conns_.end() && it->second->stage != Stage::Dead;
    }

    // 종료 로그의 공통 식별자. 메타 서버의 경기 기록과 같은 키(match_uuid)와
    // 계정 키(player_id)를 붙여야 "그 시각 그 사람이 왜 끊겼는지" 를 맞출 수
    // 있다. 아직 인증 전이거나 매치 전이면 자리를 '-' 로 채운다 — 필드가 있다
    // 없다 하면 grep 이 깨지고, 없는 것과 0 인 것도 구분이 안 된다.
    static std::string ident_of(const Conn* c) {
        std::string s = " player_id=";
        s += std::to_string(c->player_id);
        s += " match=";
        s += c->ch ? std::to_string(c->ch->match_id) : std::string("-");
        s += " match_uuid=";
        s += c->ch ? c->ch->match_uuid : std::string("-");
        return s;
    }

    // 죽은 연결은 즉시 해제하지 않는다 — 같은 배치의 뒤쪽 이벤트가 이 포인터를
    // 들고 있을 수 있다. 표시만 하고 배치 끝(sweep)에서 해제한다.
    void close_conn(Conn* c, const char* why) {
        if (!c || c->stage == Stage::Dead) return;
        RLOG_INFO("[conn " << c->id << "] close: " << why << ident_of(c));
        // 상대의 관심 변경 실패가 이 연결의 종료로 재진입할 수 있다.
        // 종료 표시는 효과보다 먼저, room/ch 관계 해제는 상대 재개 뒤에 한다.
        c->stage = Stage::Dead;
        pause_peer_read(c, false);
        // 보류 송신은 여기서 포기한다 — 소켓을 닫는 마당에 흘려보낼 곳이 없다.
        // 전역 예산도 같이 돌려준다.
        release_tx(c);
        reactor_->remove(c->fd);
        timers_.cancel(c);
        net::tcp_close(c->sock);
        // 정책상 인증 대기 몫은 여기서 반환한다. 큐에 남은 작업은 취소 깃발로
        // HTTP 시작을 건너뛰지만, 이미 실행 중인 HTTP를 강제로 중단하지는 않는다.
        // 실제 작업 저장소는 Offload가 완료/회수까지 별도 슬롯으로 제한한다.
        if (c->auth_cancel) {
            c->auth_cancel->store(true, std::memory_order_release);
            c->auth_cancel.reset();
        }
        pending_auth_.erase(c->id);
        release_pending_auth_ip(c->id);
        c->handshake_slot.reset();
        c->session_slot.reset();
        c->lease.reset();

        if (c->room) {
            Room* r = c->room;
            const std::string code = r->code;
            c->room = nullptr;
            (c->is_host ? r->host : r->guest) = nullptr;
            Conn* peer = c->is_host ? r->guest : r->host;
            if (!r->host && !r->guest) rooms_.erase(code);
            if (alive(peer)) {
                peer->ready = false;
                // 송신 실패가 peer도 닫고 Room을 지울 수 있다. 만기를 먼저 설정해
                // 중첩 close_conn이 취소하게 하고, 송신 뒤에는 r을 사용하지 않는다.
                timers_.arm(peer, Clock::now() + kRoomGuestWait);
                send_room_info(peer, code, kStatusGoneFull, 1);
            }
        }
        if (c->ch) {
            Channel* ch = c->ch;
            (c->is_a ? ch->a : ch->b) = nullptr;
            if (ch->disconnect_side == 0) ch->disconnect_side = c->is_a ? 1 : 2;
            on_channel_peer_lost(ch);
            // 살아남은 쪽도 정리한다. 스레드 모델은 방향별 스레드가 함께 접히면서
            // 두 소켓이 같이 닫혔는데, 루프 모델에는 그 동반 종료가 없어 남은 쪽이
            // 아무 통지도 못 받은 채 타임아웃까지 기다렸다 — 수락 로비에서 30초,
            // 포워딩 중이면 유휴 15초. 한 번의 접속으로 상대의 시간을 사는 셈이었다.
            if (ch->finalize_inflight || ch->delivering_result) ch->close_survivor_pending = true;
            else close_channel_survivor(ch, "상대 이탈");
        }
        // 큐 대기 중이었다면 큐에서도 뺀다.
        for (auto it = queue_.begin(); it != queue_.end(); ++it) {
            if (*it == c) { queue_.erase(it); break; }
        }
        dying_.push_back(c);
        // 전역 동시 연결 수는 여기서 줄인다. 샤드로 인계된 연결도 결국 이 경로를
        // 지나므로, 어느 루프가 닫든 정확히 한 번 줄어든다.
        g_conn_count.fetch_sub(1, std::memory_order_relaxed);
    }

    void sweep() {
        for (Conn* c : dying_) conns_.erase(c);
        dying_.clear();
        // 양쪽이 사라지고 finalize 도 끝난 채널을 정리한다.
        for (auto it = channels_.begin(); it != channels_.end();) {
            Channel* ch = it->second.get();
            if (!ch->a && !ch->b && !ch->finalize_inflight) {
                // 활성 매치 수는 여기서만 줄인다 — 샤드 인계(extract)는 소유만
                // 옮길 뿐 매치가 끝난 것이 아니다.
                g_match_count.fetch_sub(1, std::memory_order_relaxed);
                it = channels_.erase(it);
            }
            else ++it;
        }
    }

    // fd 가 말라 accept 가 실패했다. 리스너를 관심에서 내려 스핀을 끊는다.
    // 관심을 안 내리고 그냥 return 하면 레벨 트리거가 즉시 다시 깨운다.
    void pause_accept() {
        // 주기 상태 줄에도 남긴다. WARN 한 줄은 지나가면 끝이지만, 이 값은
        // 사후에 "언제부터 몇 번 마르고 있었나" 를 말해 준다.
        g_reject_out_of_fds.fetch_add(1, std::memory_order_relaxed);
        if (accept_paused_) return;
        accept_paused_  = true;
        accept_rearm_at_ = Clock::now() + kAcceptBackoff;
        reactor_->modify(listen_.fd(), 0u, &listen_token_);
        // 이건 운영자가 반드시 봐야 하는 사건이다 — LimitNOFILE 이 --max-conns 를
        // 못 받치고 있다는 뜻이고, 그대로 두면 접속 거부가 계속된다.
        RLOG_WARN("[relay] fd 고갈로 accept 중단 "
                  << kAcceptBackoff.count() << "ms (conns="
                  << g_conn_count.load(std::memory_order_relaxed) << "/" << g_max_conns
                  << ") — LimitNOFILE 이 --max-conns 를 받치는지 확인하라");
    }

    void resume_accept_if_due(TimePoint now) {
        if (!accept_paused_ || now < accept_rearm_at_) return;
        accept_paused_ = false;
        reactor_->modify(listen_.fd(), net::kRead, &listen_token_);
        RLOG_INFO("[relay] accept 재개");
    }

    // ── accept ───────────────────────────────────────────────────────────────

    void on_accept() {
        // 준비된 연결을 다 비운다 — 레벨 트리거라도 한 번에 처리하는 편이 낫다.
        for (;;) {
            net::AcceptResult ar = net::AcceptResult::Ok;
            net::TcpSocket s = net::tcp_accept(listen_, &ar);
            if (!s.valid()) {
                if (ar == net::AcceptResult::FdExhausted) pause_accept();
                return;
            }
            net::tcp_set_sndbuf(s, kKernelSndBufBytes);

            // 앞단 표(conns_)가 아니라 전역 카운터를 본다. 포워딩이 시작되면
            // 연결이 샤드 루프로 인계돼 앞단 표에서 빠지므로, 표 크기로 재면
            // --loops 가 3 이상일 때 경기 중인 사람들이 통째로 안 세어진다 —
            // 상한이 4096 인데 실제로는 그보다 훨씬 많이 받아들이게 된다.
            // 이 카운터는 등록에 성공한 뒤 늘고 close_conn 에서만 주는데, 샤드로
            // 넘어간 연결도 결국 그 경로를 지나므로 어느 루프가 닫든 정확히 한 번이다.
            if (g_conn_count.load(std::memory_order_relaxed) >= g_max_conns) {
                g_reject_conn_cap.fetch_add(1, std::memory_order_relaxed);
                RLOG_INFO("[relay] 거절: 연결 상한 도달 (" << g_max_conns << ")");
                reject_socket(s, net::RejectReason::ServerFull,
                              "server is full, try again shortly");
                continue;
            }
            // 상한이 세는 단위(key)와 사람이 읽고 밴할 주소(peer)를 나눈다.
            // IPv6 는 key 가 /64 버킷이라 그것만 찍으면 어느 주소를 막아야 할지
            // 알 수 없고, peer 만 찍으면 왜 걸렸는지(같은 버킷의 다른 주소들)를
            // 알 수 없다. 둘 다 남겨야 로그만 보고 조치할 수 있다.
            std::string key  = net::tcp_peer_admission_key(s, g_ipv6_prefix_bits);
            std::string peer = net::tcp_peer_ip(s);
            if (key.empty()) key = "fd:" + std::to_string(s.fd());  // 공멸 방지
            if (peer.empty()) peer = key;
            // 두 상한을 독립적으로 건다 — 세션 슬롯을 못 얻어도, 핸드셰이크
            // 슬롯을 못 얻어도 거절이다.
            auto session_slot =
                g_gateway_ip ? nullptr : IpAdmission::acquire(key, IpAdmission::Kind::Session);
            if (!g_gateway_ip && !session_slot) {
                g_reject_ip_session.fetch_add(1, std::memory_order_relaxed);
                RLOG_INFO("[relay] 거절: per-IP session 상한 peer=" << peer
                          << " bucket=" << key);
                reject_socket(s, net::RejectReason::IpSessionLimit,
                              "too many connections from your address");
                continue;
            }
            auto handshake_slot =
                g_gateway_ip ? nullptr : IpAdmission::acquire(key, IpAdmission::Kind::Handshake);
            if (!g_gateway_ip && !handshake_slot) {
                g_reject_ip_handshake.fetch_add(1, std::memory_order_relaxed);
                RLOG_INFO("[relay] 거절: per-IP handshake 상한 peer=" << peer
                          << " bucket=" << key);
                reject_socket(s, net::RejectReason::IpHandshakeLimit,
                              "too many connection attempts from your address");
                continue;
            }

            const uint32_t id = conn_ids_.take();
            if (id == 0) {
                RLOG_WARN("[relay] 연결 ID 공간 소진 — 새 연결 거절");
                net::tcp_close(s);
                continue; // 지역 admission 슬롯도 반납한다.
            }
            auto c = std::make_unique<Conn>();
            c->sock = std::move(s);
            c->fd   = c->sock.fd();
            c->id   = id;
            c->handshake_slot = std::move(handshake_slot);
            c->session_slot   = std::move(session_slot);
            c->ip             = key;
            c->last_activity = Clock::now();
            // 버킷 시계도 여기서 출발시킨다. 기본값(epoch)으로 두면 첫 읽기의 경과가
            // "부팅 이후 전체" 로 계산된다 — 천장에서 잘려 결과는 같지만, 그건 우연히
            // 맞는 것이지 의도가 아니다.
            c->rate_refilled_at = c->last_activity;
            Conn* raw = c.get();
            if (!reactor_->add(raw->fd, net::kRead, raw)) {
                RLOG_WARN("[relay] fd 등록 실패 — 거절");
                net::tcp_close(raw->sock);
                continue;   // c 소멸 → 두 슬롯 자동 반납
            }
            timers_.arm(raw, Clock::now() + kFirstFrameTimeout);
            conns_[raw] = std::move(c);
            // 등록에 성공한 뒤에 센다 — close_conn 을 지나지 않고 사라지는
            // 연결(위 등록 실패 경로)까지 세면 카운터가 영영 안 돌아온다.
            g_conn_count.fetch_add(1, std::memory_order_relaxed);
            RLOG_DEBUG("[conn " << raw->id << "] accepted from " << key);
        }
    }

    // ── 송신(backpressure) ───────────────────────────────────────────────────
    // 논블로킹으로 최대한 보내고 남는 것은 tx 에 쌓는다. 상대가 안 읽어 tx 가
    // 한계를 넘으면 그 소켓으로 흘려보내는 쪽의 읽기를 멈춘다.
    enum class TxAppend { stored, local_limit, global_limit, allocation_failed };

    // 단일 Conn 소유자가 호출한다. 전역 몫만 CAS로 예약하고 저장 실패 시 반납한다.
    static TxAppend append_tx(Conn* c, const uint8_t* data, size_t len) {
        if (c->tx.size() > kSendHardCap || len > kSendHardCap - c->tx.size())
            return TxAppend::local_limit;
        size_t total = 0;
        if (!try_reserve_bytes(g_tx_total, g_tx_budget, len, total))
            return TxAppend::global_limit;
        try {
            if (len) c->tx.insert(c->tx.end(), data, data + len);
        } catch (const std::bad_alloc&) {
            g_tx_total.fetch_sub(len, std::memory_order_relaxed);
            return TxAppend::allocation_failed;
        } catch (const std::length_error&) {
            g_tx_total.fetch_sub(len, std::memory_order_relaxed);
            return TxAppend::allocation_failed;
        }
        for (size_t peak = g_tx_peak.load(std::memory_order_relaxed); total > peak;) {
            if (g_tx_peak.compare_exchange_weak(peak, total, std::memory_order_relaxed)) break;
        }
        return TxAppend::stored;
    }

    bool queue_send(Conn* dst, const uint8_t* data, size_t len) {
        if (!dst || dst->stage == Stage::Dead || dst->drain_then_close) return false;
        size_t sent = 0;
        if (dst->tx.empty() && !net::tcp_send_some(dst->sock, data, len, sent)) {
            close_conn(dst, "send 실패");
            return false;
        }
        if (sent < len) {
            switch (append_tx(dst, data + sent, len - sent)) {
                case TxAppend::local_limit:
                    close_conn(dst, "송신 버퍼 하드 상한 초과");
                    return false;
                case TxAppend::global_limit:
                    g_reject_tx_budget.fetch_add(1, std::memory_order_relaxed);
                    reject_conn(dst, net::RejectReason::TxBudget,
                                "server memory budget exhausted", "tx 전역 예산 초과");
                    return false;
                case TxAppend::allocation_failed:
                    close_conn(dst, "송신 버퍼 할당 실패");
                    return false;
                case TxAppend::stored: break;
            }
            if (!arm_write(dst, true)) return false;
            if (dst->tx.size() >= kSendHighWater) pause_peer_read(dst, true);
        }
        return dst->stage != Stage::Dead;
    }

    // 논리 대기량을 반환한다. capacity/RSS는 이 카운터의 단위가 아니다.
    static void release_tx(Conn* c) {
        g_tx_total.fetch_sub(c->tx.size(), std::memory_order_relaxed);
        std::vector<uint8_t>().swap(c->tx);
    }

    // 대기 왕복 하나의 주소 몫을 반납한다. 등록된 적 없는 id 에는 아무 일도
    // 하지 않으므로 여러 경로(완료·취소·연결 소멸)에서 불려도 안전하다.
    void release_pending_auth_ip(uint32_t conn_id) {
        auto it = pending_auth_ip_of_.find(conn_id);
        if (it == pending_auth_ip_of_.end()) return;
        auto cit = pending_auth_by_ip_.find(it->second);
        if (cit != pending_auth_by_ip_.end() && --cit->second == 0)
            pending_auth_by_ip_.erase(cit);
        pending_auth_ip_of_.erase(it);
    }

    // 로비 만기로 걷히는 페어에서 "짝이 잡혔는데 끝내 침묵한" 쪽 전부에 값을
    // 매긴다. 연쇄 종료가 상대를 데려가기 전에 불러야 한다.
    void charge_lobby_no_shows(Conn* c) {
        const TimePoint now = Clock::now();
        if (c && c->stage == Stage::Lobby && !c->ready)
            LobbyNoShowBudget::charge(c->ip, now);
        Conn* peer = c ? feeder_of(c) : nullptr;
        if (peer && peer->stage == Stage::Lobby && !peer->ready)
            LobbyNoShowBudget::charge(peer->ip, now);
    }

    // 사유는 기존 바이트 뒤에만 붙인다. 예산/할당이 허용하지 않으면 통지를
    // 포기하고 닫는다. 성공해도 한 번의 송신 시도는 상대의 수신 보장이 아니다.
    void reject_conn(Conn* c, net::RejectReason reason, const char* text,
                     const char* why) {
        if (!c || c->stage == Stage::Dead) return;
        try {
            const auto fr = build_reject(reason, text);
            if (append_tx(c, fr.data(), fr.size()) == TxAppend::stored) {
                size_t sent = 0;
                (void)net::tcp_send_some(c->sock, c->tx.data(), c->tx.size(), sent);
                // 실패 전 일부가 수락된 경우에도 그 접두사는 다시 보내지 않는다.
                if (sent) {
                    c->tx.erase(c->tx.begin(), c->tx.begin() + sent);
                    g_tx_total.fetch_sub(sent, std::memory_order_relaxed);
                }
            }
        } catch (const std::bad_alloc&) {
            // 거절 프레임 생성도 최선의 노력이다.
        }
        close_conn(c, why);
    }

    // dst 로 흘려보내는 쪽. 포워딩 중이면 채널 상대, 룸 단계면 룸 상대다.
    // 예전에는 채널만 봤는데, 룸 단계 Conn 은 채널이 없어 백프레셔가 통째로
    // 무효였다 — 상대가 안 읽는 동안 CHAT 이 룸 대기 시간 내내 tx 에 쌓였다.
    Conn* feeder_of(Conn* dst) {
        if (Channel* ch = dst->ch) return (dst == ch->a) ? ch->b : ch->a;
        if (Room* r = dst->room)   return dst->is_host ? r->guest : r->host;
        return nullptr;
    }

    bool arm_write(Conn* c, bool want) {
        if (c->stage == Stage::Dead) return false;
        if (c->want_write == want) return true;
        const unsigned interest = (c->read_paused ? 0u : net::kRead) |
                                  (want ? net::kWrite : 0u);
        if (!reactor_->modify(c->fd, interest, c)) {
            close_conn(c, "Reactor 쓰기 관심 변경 실패");
            return false;
        }
        c->want_write = want;
        return true;
    }

    // 흐른 시간만큼 토큰을 채운다(천장까지).
    //
    // 충전 시각을 now 로 "덮어쓰지" 않고 실제로 지급한 만큼만 민다. ms 는 내림이라
    // 밀리초 미만 잔여가 남는데, 시계를 now 로 옮기면 그 잔여가 매 읽기마다 소각돼
    // 실효 충전률이 읽기 케이던스에 좌우된다 — 읽기가 촘촘할수록 더 많이 탄다.
    // 실측(2026-08-23 Linux): 106B 프레임을 1.8ms 간격, 즉 상한의 94%(61,603 B/s)로
    // 보내는 송신자가 백프레셔 한 번 없이 49.8초 만에 "byte rate 초과" 로 끊겼다
    // (역산한 실효 충전 ≈36.5 KiB/s = 상한의 57%). 같은 바이트레이트를 20ms 케이던스
    // 로 내면 살아남았다 — 상한이 케이던스에 좌우된다는 뜻이다. 바이트 미만 잔여도
    // rate_carry 로 넘겨야 두 케이던스가 같은 판정을 받는다.
    //
    // 멈춰 세워 둔 동안에는 채우지 않는다. 그 구간의 몫은 재개할 때
    // grant_pause_credit 이 천장 없이 따로 지급하므로, 여기서도 채우면 같은 시간을
    // 두 번 세어 실효 상한이 2배가 된다.
    static void refill_tokens(Conn* c, TimePoint now) {
        if (c->read_paused || now <= c->rate_refilled_at) return;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now - c->rate_refilled_at).count();
        if (ms <= 0) return;
        c->rate_refilled_at += std::chrono::milliseconds(ms);
        const long long num = ms * (long long)kMaxBytesPerSecond + c->rate_carry;
        const size_t refill = (size_t)(num / 1000);
        c->rate_carry = (int)(num % 1000);
        c->rate_tokens = (refill >= kRateBurstBytes - c->rate_tokens)
                             ? kRateBurstBytes
                             : c->rate_tokens + refill;
    }

    // 재개하는 순간, "이 pause 가 만든 빚" 을 갚을 일회성 예산을 확정한다.
    //
    // 멈춰 있던 동안 상대가 밀어 넣은 바이트는 상대의 커널 송신 버퍼와 우리 수신
    // 버퍼에 그대로 남아 있다가 재개하는 순간 한꺼번에 들어온다. 그건 상대가 규정을
    // 넘겨 몰아친 게 아니라 **우리가 귀를 닫고 있어서** 생긴 적체다. 규정을 지킨
    // 송신자가 그 구간에 제시할 수 있었던 최대치가 정확히 (상한 × 멈춰 있던 시간)
    // 이므로, 그만큼을 천장과 무관하게 얹어 준다. 그 이상은 우리가 만든 적체가
    // 아니므로 평소 요금 그대로다.
    //
    // ab2a9a2 가 없앤 옛 면제(재개 후 3초 무제한)와 결정적으로 다른 점:
    //   · 크기가 시간 창이 아니라 **그 pause 자신의 길이에서 나온 바이트** 다.
    //   · 그래서 갱신되지 않는다. pause 구간들은 서로 겹치지 않고, 그동안 버킷
    //     시계는 멈춰 있으므로(refill_tokens 의 read_paused 갈래) 두 몫이 같은
    //     시간을 두 번 세지 않는다. 단, 구간 시작에 남은 credit은 이월되므로
    //     임의 구간의 허용량을 일반 토큰 버킷 식 하나로 한정할 수는 없다.
    //
    // 예산에는 천장을 두지 않는다(포화 덧셈만 한다). 천장을 두면 [B] 가 되살아나기
    // 때문이다: 상대가 상한 직전마다 조금씩 빼내면 pause 상한은 발화하지 않은 채
    // 총 멈춤 시간이 얼마든지 길어질 수 있고, 그동안 규정을 지킨 송신자의 적체는
    // 자기 커널 송신 버퍼가 허용하는 만큼(이 호스트 tcp_wmem 최대 4 MiB) 자란다.
    // 천장은 그 적체가 얼마나 커질 수 있는지를 우리가 모른 채 고르는 값이라, 어떤
    // 값을 골라도 송신 버퍼가 더 큰 클라이언트에서는 부족하다. 실측: 천장을 2 MiB
    // (버스트 한도 2개분)로 두자 3.9 MB 를 60초에 걸쳐 제시한 규정 준수 송신자
    // (54 KiB/s < 상한)가 전속력 배수 시점에 "byte rate 초과" 로 끊겼다.
    //
    // pause 동안의 몫은 별도 credit으로 이월한다. 따라서 임의 구간의
    // 버스트 상한에는 그 구간 시작의 기존 credit도 포함해야 한다. 일반 토큰
    // 버킷의 burst + rate * 기간만으로 설명할 수 없다. 저장소 상한은 tx와
    // 수신 정책이 따로 담당하며, credit은 실제 메모리 사용량이 아니다.
    static void grant_pause_credit(Conn* c, TimePoint now) {
        if (c->paused_since == TimePoint{} || now <= c->paused_since) return;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now - c->paused_since).count();
        if (ms <= 0) return;
        const size_t owed = (size_t)((ms * (long long)kMaxBytesPerSecond) / 1000);
        c->pause_credit = (owed > SIZE_MAX - c->pause_credit)
                              ? SIZE_MAX : c->pause_credit + owed;
    }

    void pause_peer_read(Conn* dst, bool pause) {
        Conn* src = feeder_of(dst);
        if (!src || src->stage == Stage::Dead || src->drain_then_close) return;
        if (src->read_paused == pause) return;
        const TimePoint now = Clock::now();
        // 멈추기 직전까지의 몫을 확정하고 나서 시계를 세운다(read_paused 를 켜면
        // refill_tokens 가 더 이상 채우지 않는다). 순서가 뒤집히면 pause 직전 구간의
        // 토큰을 잃는다.
        if (pause) refill_tokens(src, now);
        src->read_paused = pause;
        unsigned interest = (pause ? 0u : net::kRead) |
                            (src->want_write ? net::kWrite : 0u);
        if (!reactor_->modify(src->fd, interest, src)) {
            close_conn(src, "Reactor 읽기 관심 변경 실패");
            return;
        }
        if (pause) {
            src->paused_since = now;
            // 밖에서 pause 시계를 볼 방법이 이 줄뿐이다. "누가 얼마나 오래 멈춰
            // 있었나" 는 이 결함군의 첫 질문인데, 소켓 밖에서는 "언젠가 끊겼다" 만
            // 보인다. 임계값 아래면 인자 평가도 없다.
            RLOG_DEBUG("[conn " << src->id << "] read_paused=1 peer_tx="
                       << dst->tx.size() << " tokens=" << src->rate_tokens);
            return;
        }
        // 재개하는 순간 유휴 데드라인을 새로 건다. 멈춰 있는 동안에는 읽기 이벤트가
        // 없어 last_activity 가 굳어 있었으므로, 그대로 두면 풀자마자 만기로 끊긴다.
        src->last_activity = now;
        // 그리고 우리가 강요한 침묵을 상대에게 청구하지 않도록 빚을 갚는다.
        const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(
                              now - src->paused_since).count();
        grant_pause_credit(src, now);
        src->paused_since = TimePoint{};
        RLOG_DEBUG("[conn " << src->id << "] read_paused=0 held=" << held
                   << "ms credit=" << src->pause_credit
                   << " tokens=" << src->rate_tokens);
        // 버킷 시계도 여기서 다시 켠다 — 멈춰 있던 구간은 위에서 예산으로 지급했다.
        src->rate_refilled_at = now;
        src->rate_carry = 0;
        if (src->stage == Stage::Forward) {
            timers_.arm(src, src->last_activity + idle_timeout());
        }
    }

    void on_writable(Conn* c) {
        if (c->tx.empty()) {
            if (c->drain_then_close) close_conn(c, "최종 통지 배수 완료");
            else arm_write(c, false);
            return;
        }
        size_t sent = 0;
        if (!net::tcp_send_some(c->sock, c->tx.data(), c->tx.size(), sent)) {
            close_conn(c, "send 실패");
            return;
        }
        if (sent) {
            c->tx.erase(c->tx.begin(), c->tx.begin() + sent);
            g_tx_total.fetch_sub(sent, std::memory_order_relaxed);
            // 자기 큐에서 실제로 바이트를 빼냈다고 기록한다. pause 상한은 이
            // 시각으로 판정한다 — low-water 이하로 내려갈 때(= 재개할 때)만 쳐
            // 주면, tx 가 high-water 위에 걸친 채 조금씩 빼내는 진짜 느린 독자가
            // "한 바이트도 안 빼낸" 쪽과 구분되지 않아 끊긴다.
            c->tx_drained_at = Clock::now();
        }
        if (c->tx.empty()) {
            if (c->drain_then_close) {
                close_conn(c, "최종 통지 배수 완료");
                return;
            }
            if (!arm_write(c, false)) return;
            pause_peer_read(c, false);   // 밀림이 풀렸으니 상대 읽기 재개
        } else if (!c->drain_then_close && c->tx.size() <= kSendLowWater) {
            pause_peer_read(c, false);
        }
    }

    // ── 수신 ─────────────────────────────────────────────────────────────────
    void on_readable(Conn* c, bool transport_error = false) {
        if (c->drain_then_close) return;
        if (c->stage == Stage::Dead) return;
        // 같은 배치의 앞선 콜백이 Read를 내렸어도 HUP/ERR는 별도로 온다.
        // 중지 중에는 데이터를 소비하지 않되 terminal 이벤트로 스핀하지 않는다.
        if (c->read_paused) {
            if (transport_error) close_conn(c, "읽기 중지 중 수송 종료/오류");
            return;
        }
        const size_t before = c->rx.size();
        if (!net::tcp_recv_some(c->sock, c->rx)) {
            close_conn(c, "peer 종료");
            return;
        }
        const size_t got = c->rx.size() - before;
        if (got == 0) return;   // 준비성만 왔고 실제 데이터는 없음

        const TimePoint now = Clock::now();
        c->last_activity = now;
        // 흐른 시간만큼 토큰을 채운다(천장까지).
        refill_tokens(c, now);
        // 멈춰 세워 둔 동안 쌓인 적체는 먼저 pause 예산에서 갚는다 — 우리가 읽기를
        // 멈춰서 생긴 몫을 상대의 레이트로 청구하지 않기 위해서다. 예산은 재개
        // 시점에 그 pause 의 길이로 확정된 일회성이며 여기서 쓴 만큼 줄기만 한다.
        size_t charge = got;
        if (c->pause_credit) {
            const size_t paid = (charge < c->pause_credit) ? charge : c->pause_credit;
            c->pause_credit -= paid;
            charge           -= paid;
        }
        // 레이트 상한은 단계를 가리지 않는다. 예전에는 Forward 에만 걸려 있었는데,
        // 정작 위험한 쪽은 반대였다 — 큐 대기와 인증 왕복 단계는 rx 를 소비하지 않고
        // 쌓아 두기만 하므로(뒤 단계로 넘겨야 하는 잔여 바이트를 잃지 않으려고),
        // 상한이 없으면 한 연결이 메모리를 무한히 먹는다.
        if (charge > c->rate_tokens) {
            close_conn(c, "byte rate 초과");
            return;
        }
        c->rate_tokens -= charge;
        // 레이트 상한만으로는 "느리게, 오래" 붓는 것을 못 막는다. 누적 버퍼에도
        // 상한을 건다. 재파싱이 매 읽기마다 도는 단계가 있어(on_queued 는 잔여를
        // 보존하려고 사본을 파싱한다) 상한이 없으면 비용이 O(n^2) 로 자라 단일 루프
        // 스레드를 통째로 잡아먹는다 — 진행 중인 모든 매치가 함께 멈춘다.
        if (c->rx.size() > kMaxLobbyBufBytes) {
            close_conn(c, "수신 버퍼 상한 초과");
            return;
        }

        switch (c->stage) {
            case Stage::FirstFrame: on_first_frame(c); break;
            case Stage::Room:       on_room(c);        break;
            case Stage::Lobby:      on_lobby(c);       break;
            case Stage::Forward:    on_forward(c);     break;
            case Stage::Queued:     on_queued(c);      break;
            case Stage::Auth:       break;  // 인증 중 — rx 에 쌓아 두고 나중에 처리
            case Stage::Dead:       break;
        }
    }

    // 첫 프레임에서 큐/룸 진로를 기록하고 인증을 오프로드한다.
    void on_first_frame(Conn* c) {
        // Only the dedicated loopback listener accepts a gateway preface.
        // Global admission and the first-frame timer already cover this read.
        if (g_gateway_ip && !c->session_slot) {
            constexpr char prefix[] = "PROXY ";
            for (size_t i = 0; i < sizeof(prefix)-1 && i < c->rx.size(); ++i) {
                if (c->rx[i] != prefix[i]) { close_conn(c, "missing gateway header"); return; }
            }
            auto end = std::find(c->rx.begin(), c->rx.end(), '\n');
            if (end - c->rx.begin() >= 107) { close_conn(c, "invalid gateway header"); return; }
            if (end == c->rx.end()) return;
            std::istringstream line(std::string(c->rx.begin(), end));
            std::string proxy, family, source, destination, extra;
            unsigned srcPort, dstPort;
            if (end == c->rx.begin() || *(end-1) != '\r' ||
                !(line >> proxy >> family >> source >> destination >> srcPort >> dstPort) ||
                line >> extra || !srcPort || srcPort > 65535 || !dstPort || dstPort > 65535 ||
                family != (source.find(':') == std::string::npos ? "TCP4" : "TCP6") ||
                core::ip_bucket_from_text(destination, 128).empty() ||
                (c->ip = core::ip_bucket_from_text(source, g_ipv6_prefix_bits)).empty()) {
                close_conn(c, "invalid gateway address");
                return;
            }
            c->rx.erase(c->rx.begin(), end + 1);
            c->session_slot = IpAdmission::acquire(c->ip, IpAdmission::Kind::Session);
            if (!c->session_slot) {
                ++g_reject_ip_session;
                reject_conn(c, net::RejectReason::IpSessionLimit, "too many connections", "IP limit");
                return;
            }
            c->handshake_slot = IpAdmission::acquire(c->ip, IpAdmission::Kind::Handshake);
            if (!c->handshake_slot) {
                ++g_reject_ip_handshake;
                reject_conn(c, net::RejectReason::IpHandshakeLimit, "too many handshakes", "IP limit");
                return;
            }
        }
        std::vector<net::Frame> frames;
        if (!net::parse_frames(c->rx, frames)) {
            // framing.h 의 계약: false 는 "스트림이 어긋났으니 호출자가 닫는다" 다.
            // 무시하면 어긋난 채로 연결이 유지되고, 이후 읽는 바이트는 전부 의미가 없다.
            close_conn(c, "프레이밍 위반");
            return;
        }
        for (size_t i = 0; i < frames.size(); ++i) {
            const net::Frame& f = frames[i];

            // 첫 명령과 같은 recv 로 이미 도착한 프레임/부분 바이트를 보존한다.
            // 버리면 CREATE/JOIN 과 붙어 온 READY 가 유실된다.
            auto keep_residual = [&] {
                std::vector<uint8_t> residual;
                for (size_t j = i + 1; j < frames.size(); ++j) {
                    auto bytes = net::build_frame(frames[j].type, frames[j].payload);
                    residual.insert(residual.end(), bytes.begin(), bytes.end());
                }
                residual.insert(residual.end(), c->rx.begin(), c->rx.end());
                c->rx = std::move(residual);
            };

            if (f.type == net::MsgType::QUEUE_JOIN) {
                std::string tok = extract_token(f.payload, 0);
                keep_residual();
                c->intent = Intent::Queue;
                begin_auth(c, std::move(tok));
                return;
            }
            if (f.type == net::MsgType::QUEUE_CANCEL) {
                close_conn(c, "큐 진입 전 QUEUE_CANCEL");
                return;
            }
            if (f.type == net::MsgType::ROOM_CREATE) {
                std::string tok = extract_token(f.payload, 0);
                keep_residual();
                c->intent = Intent::RoomCreate;
                begin_auth(c, std::move(tok));
                return;
            }
            if (f.type == net::MsgType::ROOM_JOIN) {
                // 페이로드: [code_len:1][code:N][tok_len:1][token:M]
                if (f.payload.empty()) continue;
                const uint8_t n = f.payload[0];
                if (n == 0 || n > kCodeLen || f.payload.size() < 1u + n) continue;
                c->join_code.assign(f.payload.begin() + 1, f.payload.begin() + 1 + n);
                std::string tok = extract_token(f.payload, 1u + n);
                keep_residual();
                c->intent = Intent::RoomJoin;
                begin_auth(c, std::move(tok));
                return;
            }
            // HELLO 등 낯선 프레임은 무시하고 계속 기다린다.
        }
    }

    // 인증이 끝난 뒤 첫 프레임이 정한 진로로 보낸다.
    void after_auth(Conn* c) {
        // 핸드셰이크 예산은 여기서 끝난다. 붙들고 있으면 상한 16 이 "동시 세션"
        // 예산으로 변해 NAT 뒤 다수 사용자나 loopback 테스트가 걸린다.
        // 세션 예산(session_slot)은 그대로 유지된다 — 인증을 통과했다고 해서
        // 한 주소가 전역 상한까지 연결을 쌓을 수 있어서는 안 된다.
        c->handshake_slot.reset();

        switch (c->intent) {
            case Intent::Queue:      enter_queue(c); break;
            case Intent::RoomCreate: room_create(c); break;
            case Intent::RoomJoin:   room_join(c);   break;
        }
    }

    // 인증은 meta HTTP 왕복이라 루프에서 부르면 그동안 전원이 멈춘다 — 워커로 뺀다.
    void begin_auth(Conn* c, std::string token) {
        c->stage = Stage::Auth;
        timers_.cancel(c);

        if (!meta_) {                    // unranked: 검증 없이 통과
            c->token = std::move(token);
            after_auth(c);
            return;
        }
        if (token.empty()) {
            close_conn(c, "토큰 없음 -> 거절");
            return;
        }

        // 대기 중인 왕복이 이미 상한만큼 있으면 줄을 더 늘리지 않고 거절한다.
        // 취소만으로는 절반이다 — 취소는 "죽은 연결" 의 일을 지울 뿐이고, 살아
        // 있는 연결이 상한까지 몰려오면 줄은 여전히 길어진다. 그때 조용히
        // 세워 두면 그 사람은 어차피 자기 클라이언트의 타임아웃까지 기다렸다
        // 실패하므로, 기다리게 하는 대신 지금 사유를 밝히고 보낸다. 스레드
        // 모델이 워커가 다 찼을 때 하는 것과 같은 선택이다 — 굶기는 대신 거절.
        if (pending_auth_.size() >= g_max_pending_auth) {
            g_reject_auth_backlog.fetch_add(1, std::memory_order_relaxed);
            RLOG_WARN("[relay] 거절: 인증 대기 상한 (" << pending_auth_.size()
                      << "/" << g_max_pending_auth << ")");
            reject_conn(c, net::RejectReason::AuthBacklog,
                        "server is busy authenticating, try again shortly",
                        "인증 대기 상한");
            return;
        }

        // 전역 상한만으로는 줄의 길이만 정해질 뿐 **누가 그 줄을 차지하는지** 는
        // 정해지지 않는다. meta 가 느려지면 왕복이 오래 머무는데, 그때 한두
        // 주소가 상한까지 몰아넣으면 나머지 전원이 굶는다 — 거절 사유가 남으니
        // 조용히 죽지는 않지만, 막힌 사람 입장에서는 서버가 통째로 닫힌 것과
        // 같다. per-IP 입장 슬롯(ip_admission.h)이 동시 연결에 하는 일을 여기서
        // 대기 왕복에 한다. 몫은 전역의 1/8 이되 최소 2 는 준다 — 1 이면 한 사람이
        // 두 번째 탭을 여는 평범한 일이 막히고, 그건 방어가 아니라 고장이다.
        const size_t per_ip_cap = std::max<size_t>(2, g_max_pending_auth / 8);
        // find 로 본다 — operator[] 로 조회하면 지나가는 주소마다 0 짜리 항목이
        // 생겨 이 방어 자체가 메모리 증가 경로가 된다.
        const auto   pit = pending_auth_by_ip_.find(c->ip);
        const size_t cur = (pit == pending_auth_by_ip_.end()) ? 0u : pit->second;
        if (cur >= per_ip_cap) {
            g_reject_auth_backlog.fetch_add(1, std::memory_order_relaxed);
            RLOG_INFO("[relay] 거절: per-IP 인증 대기 상한 (" << c->ip << " "
                      << cur << "/" << per_ip_cap << ")");
            reject_conn(c, net::RejectReason::AuthBacklog,
                        "too many pending sign-ins from your address",
                        "per-IP 인증 대기 상한");
            return;
        }

        // continuation 은 Conn* 이 아니라 conn id 를 포착한다 — 인증 왕복 사이에
        // 그 연결이 끊겨 객체가 사라졌을 수 있기 때문이다. 재개 시점에 id 로 다시
        // 찾고, 없으면 조용히 버린다.
        const uint32_t cid = c->id;
        meta::client::MetaClient* meta = meta_;
        // 취소 깃발은 Conn 보다 오래 산다 — 워커가 작업을 집는 시점에 Conn 은
        // 이미 없을 수 있고, 그때 읽어야 하는 것이 바로 이 값이다.
        c->auth_cancel = std::make_shared<std::atomic<bool>>(false);
        auto cancel = c->auth_cancel;
        pending_auth_.insert(cid);
        ++pending_auth_by_ip_[c->ip];
        pending_auth_ip_of_[cid] = c->ip;
        const bool queued = offload_->submit(
            [this, meta, token, cid, cancel]() -> Offload::Cont {
                // 큐에서 기다리는 동안 그 연결이 죽었으면 왕복 자체를 하지
                // 않는다. 이 검사가 없으면 이미 아무도 기다리지 않는 응답을
                // 위해 워커 하나가 왕복 한 번(배포 대상에서 수십~수백 ms)을
                // 통째로 쓰고, 그 시간은 뒤에 선 진짜 사용자가 낸다.
                // g_running 도 같이 본다 — 종료 중에는 이 큐를 다 비우느라
                // graceful 종료가 큐 길이만큼 늦어졌다.
                if (cancel->load(std::memory_order_acquire) ||
                    !g_running.load(std::memory_order_relaxed)) {
                    return {};   // continuation 없음 — 루프는 이 작업을 보지도 않는다
                }
                auto auth = meta->consume_game_ticket(token);
                return [this, cid, auth, token]() { resume_auth(cid, auth, token); };
            }, [this, cid] {
                RLOG_WARN("[relay] 인증 작업 예외 — 입장 거절");
                resume_auth(cid, std::nullopt, {});
            });
        if (!queued) reject_conn(c, net::RejectReason::AuthBacklog,
                                 "authentication service is busy, try again shortly",
                                 "오프로드 종료/용량 상한 — 인증 불가");
    }

    void resume_auth(uint32_t conn_id,
                     std::optional<meta::client::AuthInfo> auth,
                     const std::string& token) {
        Conn* c = find_by_id(conn_id);
        if (!c || c->stage != Stage::Auth) return; // 종료되었거나 이미 적용한 응답
        pending_auth_.erase(conn_id);
        release_pending_auth_ip(conn_id);
        // 왕복이 끝났으니 취소 깃발도 역할을 다했다. 남겨 두면 이후 close_conn 이
        // 아무도 안 보는 값을 세우게 되고, "깃발이 있다 = 큐에 일이 있다" 라는
        // 읽기가 깨진다.
        c->auth_cancel.reset();
        if (!auth) {
            close_conn(c, "meta verify 실패 -> 거절");
            return;
        }
        c->player_id = auth->player_id;
        c->elo       = auth->elo;
        c->username  = auth->username;
        c->token     = token;
        c->icon      = auth->selected_icon_id.empty() ? "default" : auth->selected_icon_id;
        c->lease     = PlayerSessionLease::acquire(c->player_id);
        if (!c->lease) {
            close_conn(c, "동일 player_id 중복 세션 -> 거절");
            return;
        }
        RLOG_DEBUG("[conn " << c->id << "] authed player_id=" << c->player_id
                   << " elo=" << c->elo);
        // unranked 경로(begin_auth 의 !meta_ 분기)와 반드시 같은 문을 통과해야 한다.
        // 여기서 enter_queue 를 직접 부르면 두 가지가 조용히 깨진다:
        //   - 핸드셰이크 슬롯이 안 풀려 per-IP "동시 핸드셰이크" 예산이 "동시 세션"
        //     예산으로 변한다 (NAT 뒤 다수 사용자가 서로를 굶긴다).
        //   - c->intent 가 무시되어 랭크드 ROOM_CREATE/ROOM_JOIN 이 매치메이킹으로
        //     끌려간다.
        after_auth(c);
    }

    Conn* find_by_id(uint32_t id) {
        for (auto& [ptr, up] : conns_) {
            if (up->id == id && up->stage != Stage::Dead) return ptr;
        }
        return nullptr;
    }

    // ── 룸 ───────────────────────────────────────────────────────────────────
    void send_room_info(Conn* c, const std::string& code,
                        uint8_t status, uint8_t peer_count) {
        std::vector<uint8_t> pl;
        pl.reserve(1 + code.size() + 2);
        pl.push_back((uint8_t)code.size());
        pl.insert(pl.end(), code.begin(), code.end());
        pl.push_back(status);
        pl.push_back(peer_count);
        auto fr = net::build_frame(net::MsgType::ROOM_INFO, pl);
        queue_send(c, fr.data(), fr.size());
    }

    // Registry changes are confined to this loop. Search and insertion do not yield.
    std::string generate_code() {
        auto code = selectRoomCode(roomCodeRandomWord, [this](const std::string& c) {
            return rooms_.count(c) != 0;
        });
        return code ? std::move(*code) : std::string{};
    }

    void room_create(Conn* c) {
        std::string code = generate_code();
        if (code.empty()) { close_conn(c, "룸 코드 발급 실패"); return; }
        auto up = std::make_unique<Room>();
        up->code = code;
        up->host = c;
        Room* r = up.get();
        rooms_[code] = std::move(up);

        c->room = r;
        c->is_host = true;
        c->stage = Stage::Room;
        // 송신 실패로 닫히면 close_conn이 이 만기를 취소한다.
        timers_.arm(c, Clock::now() + kRoomGuestWait);
        send_room_info(c, code, kStatusWaiting, 1);
        if (!alive(c) || c->stage != Stage::Room) return;
        RLOG_DEBUG("[conn " << c->id << "] ROOM_CREATE " << code
                   << " player_id=" << c->player_id);
        if (!c->drain_then_close && !c->rx.empty()) on_room(c);
    }

    void room_join(Conn* c) {
        const auto now = Clock::now();
        if (!RoomGuessBudget::allowed(c->ip, now)) {
            g_reject_room_guess.fetch_add(1, std::memory_order_relaxed);
            reject_conn(c, net::RejectReason::RoomGuessLimit,
                        "too many wrong room codes from your address", "룸 코드 오답 예산 소진");
            return;
        }
        auto it = rooms_.find(c->join_code);
        if (it == rooms_.end()) {
            if (!RoomGuessBudget::charge(c->ip, now)) {
                g_reject_room_guess.fetch_add(1, std::memory_order_relaxed);
                RLOG_INFO("[relay] 거절: 룸 코드 오답 예산 소진 (" << c->ip << ")");
                reject_conn(c, net::RejectReason::RoomGuessLimit,
                            "too many wrong room codes from your address",
                            "룸 코드 오답 예산 소진");
                return;
            }
            send_room_info(c, c->join_code, kStatusNotFound, 0);
            close_conn(c, "존재하지 않는 룸 코드");
            return;
        }
        Room* r = it->second.get();
        if (r->guest || !r->host) {
            send_room_info(c, c->join_code, kStatusFull, r->host ? 1 : 0);
            close_conn(c, "룸이 가득 참");
            return;
        }
        r->guest = c;
        c->room = r;
        c->is_host = false;
        c->stage = Stage::Room;
        RLOG_DEBUG("[conn " << c->id << "] ROOM_JOIN " << r->code
                   << " player_id=" << c->player_id);

        // Conn은 배치 끝까지 보존되지만 Room은 송신 실패의 중첩 종료로
        // 즉시 삭제될 수 있다. 필요한 값과 Conn만 먼저 보관한다.
        Conn* host = r->host;
        const std::string code = r->code;
        const TimePoint dl = Clock::now() + kRoomReadyWait;
        timers_.arm(host, dl);
        timers_.arm(c, dl);
        auto together = [&] {
            return alive(c) && alive(host) && c->stage == Stage::Room &&
                   host->stage == Stage::Room && c->room && c->room == host->room;
        };
        send_room_info(host, code, kStatusWaiting, 2);
        if (!together()) return;
        send_room_info(c, code, kStatusWaiting, 2);
        if (!together()) return;
        if (!c->drain_then_close && !c->rx.empty()) on_room(c);
        if (alive(host) && host->stage == Stage::Room && !host->drain_then_close && !host->rx.empty()) on_room(host);
    }

    void on_room(Conn* c) {
        if (!alive(c) || c->stage != Stage::Room || !c->room) return;
        Room* r = c->room;
        std::vector<net::Frame> frames;
        if (!net::parse_frames(c->rx, frames)) {
            close_conn(c, "룸 단계 프레이밍 위반");   // 위 on_first_frame 주석 참고
            return;
        }
        std::vector<uint8_t> residual;
        for (const auto& f : frames) {
            Conn* peer = c->is_host ? r->guest : r->host;
            if (f.type == net::MsgType::READY) {
                if (f.payload.size() != 1 || f.payload[0] > 1) {
                    close_conn(c, "룸 READY 형식 위반");
                    return;
                }
                const bool ready = f.payload[0] == 1;
                c->ready = ready;
                if (!ready) residual.clear();
                if (peer && peer->stage != Stage::Dead) {
                    std::vector<uint8_t> pl{(uint8_t)(ready ? 1 : 0)};
                    auto fr = net::build_frame(net::MsgType::READY, pl);
                    queue_send(peer, fr.data(), fr.size());
                }
            } else if (f.type == net::MsgType::ROOM_LEAVE) {
                close_conn(c, "ROOM_LEAVE");
                return;
            } else if (f.type == net::MsgType::CHAT) {
                if (peer && peer->stage != Stage::Dead) {
                    auto fr = net::build_frame(net::MsgType::CHAT, f.payload);
                    queue_send(peer, fr.data(), fr.size());
                }
            } else if (c->ready && peer && peer->ready) {
                auto bytes = net::build_frame(f.type, f.payload);
                if (residual.size() + bytes.size() + c->rx.size() > kMaxLobbyBufBytes) {
                    close_conn(c, "룸 잔여 버퍼 상한 초과");
                    return;
                }
                residual.insert(residual.end(), bytes.begin(), bytes.end());
            }
            // queue_send가 상대와 자신을 연쇄 종료할 수 있으므로 r을 재조회한다.
            if (!alive(c) || c->stage != Stage::Room || !c->room) return;
            r = c->room;
        }
        if (r->host && r->guest && r->host->ready && r->guest->ready) {
            if (!residual.empty()) {
                residual.insert(residual.end(), c->rx.begin(), c->rx.end());
                c->rx = std::move(residual);
            }
            start_room_match(r);
        }
    }

    // 룸에서는 READY 가 이미 확정됐으므로 로비를 건너뛰고 바로 포워딩으로 간다.
    void start_room_match(Room* r) {
        Conn* host = r->host;
        Conn* guest = r->guest;
        // 키를 값으로 복사한 뒤 지운다. r->code 를 그대로 넘기면 지워질 원소 안의
        // 문자열을 키로 쓰는 셈이라, 노드가 파괴되는 순간 참조가 죽는다.
        const std::string code = r->code;
        rooms_.erase(code);             // 방은 역할을 다했다
        host->room = nullptr;
        guest->room = nullptr;

        Channel* ch = make_channel(host, guest);
        if (!ch) return;
        if (!send_match_found(host,  1, ch->seed, host->icon,  guest->icon, ch->match_uuid) ||
            !send_match_found(guest, 2, ch->seed, guest->icon, host->icon,  ch->match_uuid)) {
            close_conn(host,  "MATCH_FOUND 송신 실패");
            close_conn(guest, "MATCH_FOUND 송신 실패");
            return;
        }
        begin_forwarding(ch);
    }

    // ── 큐 ───────────────────────────────────────────────────────────────────
    void enter_queue(Conn* c) {
        // 대기 자체에는 값을 매길 수 없다 — 한가한 서버에서 오래 기다리는 것은
        // 정상이고, 대기 시간에 상한을 두면 표적이 되는 것은 공격자가 아니라
        // 조용히 기다리는 사람이다. 값을 매길 수 있는 것은 "짝이 잡혔는데 끝내
        // 아무것도 하지 않은" 이력뿐이라, 그 이력이 쌓인 주소만 여기서 막는다.
        if (!LobbyNoShowBudget::allowed(c->ip, Clock::now())) {
            g_reject_queue_noshow.fetch_add(1, std::memory_order_relaxed);
            RLOG_INFO("[relay] 거절: 매칭 후 무응답 이력 (" << c->ip << ")");
            reject_conn(c, net::RejectReason::QueueNoShow,
                        "too many abandoned matches from your address",
                        "매칭 후 무응답 예산 소진");
            return;
        }
        c->stage = Stage::Queued;
        // 큐에 세우기 전에 이미 도착해 있는 QUEUE_CANCEL 을 먼저 본다. 순서를
        // 뒤집으면(넣고 → 짝짓고 → 취소 확인) 상대가 이미 대기 중일 때 취소한
        // 사람이 그 자리에서 매칭돼 버린다. 스레드 모델도 페어링 직전에 대기자
        // 생존을 확인해 같은 것을 막는다.
        if (!c->rx.empty()) {
            on_queued(c);
            if (!alive(c)) return;
        }
        queue_.push_back(c);
        RLOG_DEBUG("[conn " << c->id << "] queued (" << queue_.size() << " 대기)"
                   << " player_id=" << c->player_id);
        try_pair();
    }

    // 큐 대기 중에는 QUEUE_CANCEL 만 본다. 그 외 바이트는 쌓아 두고 매치 성립 시
    // 로비 버퍼로 넘어간다(프레임이 세그먼트 경계에 걸쳐도 유실되지 않게).
    void on_queued(Conn* c) {
        std::vector<uint8_t> copy = c->rx;
        std::vector<net::Frame> frames;
        if (!net::parse_frames(copy, frames)) {
            // 프레이밍 계약 위반(과대 길이 선언 등)은 스트림이 이미 어긋났다는 뜻이고,
            // framing.h 의 계약도 "false 면 호출자가 닫는다" 다. 여기서 무시하면
            // 피해가 이 연결에서 끝나지 않는다: 사본을 파싱하는 구조라 그 바이트가
            // 진짜 버퍼 머리에 영원히 남아 이후 QUEUE_CANCEL 을 다시는 볼 수 없고,
            // 그 상태로 정직한 상대와 매칭된 뒤 로비에서 같은 헤더에 걸려 죽는다 —
            // 7바이트로 두 사람을 함께 가두는 셈이다.
            close_conn(c, "큐 대기 중 프레이밍 위반");
            return;
        }
        for (const auto& f : frames) {
            if (f.type == net::MsgType::QUEUE_CANCEL) {
                close_conn(c, "QUEUE_CANCEL");
                return;
            }
        }
    }

    void try_pair() {
        while (queue_.size() >= 2) {
            Conn* a = queue_.front(); queue_.pop_front();
            Conn* b = queue_.front(); queue_.pop_front();
            if (!alive(a)) { if (alive(b)) queue_.push_front(b); continue; }
            if (!alive(b)) { queue_.push_front(a); continue; }
            start_match(a, b);
        }
    }

    uint64_t next_seed() {
        // 매치 seed 는 MATCH_FOUND 로 두 클라이언트에게 그대로 나간다. 스트림에서
        // 뽑으면 받은 값이 곧 생성기 상태라 이후 모든 매치의 seed 가 계산된다 —
        // 근거와 대안은 match_seed.h 참조.
        return seed_src_.next();
    }

    // 큐·룸 두 경로가 공유하는 채널 생성. 스테이지는 호출자가 정한다 — 큐는
    // READY 핸드셰이크(로비)를 거치고, 룸은 이미 READY 라 곧장 포워딩으로 간다.
    Channel* make_channel(Conn* a, Conn* b) {
        const uint32_t id = match_ids_.take();
        if (id == 0) {
            close_conn(a, "매치 ID 공간 소진");
            close_conn(b, "매치 ID 공간 소진");
            return nullptr;
        }
        auto up = std::make_unique<Channel>();
        Channel* ch = up.get();
        ch->match_id   = id;
        ch->match_uuid = new_match_uuid();
        ch->seed       = next_seed();
        ch->verified = std::make_unique<relay::RankedGame>(ch->seed);
        ch->a = a; ch->b = b;
        ch->a_id = a->player_id; ch->b_id = b->player_id;
        ch->a_elo = a->elo;      ch->b_elo = b->elo;
        ch->a_lease = a->lease;  ch->b_lease = b->lease;
        ch->ranked = (meta_ != nullptr) && a->player_id != 0 && b->player_id != 0;
        channels_[ch->match_id] = std::move(up);
        // 활성 매치 수 — 줄이는 곳은 sweep 하나뿐이다(샤드 인계는 소유 이전일 뿐).
        g_match_count.fetch_add(1, std::memory_order_relaxed);

        a->ch = ch; a->is_a = true;
        b->ch = ch; b->is_a = false;

        RLOG_INFO("[relay] match=" << ch->match_id << " uuid=" << ch->match_uuid
                  << " paired conn " << a->id << " x " << b->id
                  << " player_id=" << a->player_id << " x " << b->player_id
                  << (ch->ranked ? " (ranked)" : " (unranked)"));
        return ch;
    }

    void start_match(Conn* a, Conn* b) {
        Channel* ch = make_channel(a, b);
        if (!ch) return;
        a->stage = Stage::Lobby;
        b->stage = Stage::Lobby;

        if (!send_match_found(a, 1, ch->seed, a->icon, b->icon, ch->match_uuid) ||
            !send_match_found(b, 2, ch->seed, b->icon, a->icon, ch->match_uuid)) {
            close_conn(a, "MATCH_FOUND 송신 실패");
            close_conn(b, "MATCH_FOUND 송신 실패");
            return;
        }
        const TimePoint deadline = Clock::now() + lobby_timeout();
        timers_.arm(a, deadline);
        timers_.arm(b, deadline);

        // 매칭 직전에 이미 도착해 있던 바이트를 로비 규칙으로 처리한다.
        if (!a->drain_then_close && !a->rx.empty()) on_lobby(a);
        if (alive(b) && !b->drain_then_close && !b->rx.empty()) on_lobby(b);
    }

    bool send_match_found(Conn* c, uint8_t role, uint64_t seed,
                          const std::string& my_icon, const std::string& peer_icon,
                          const std::string& uuid) {
        const std::string my   = my_icon.empty()   ? "default" : my_icon;
        const std::string peer = peer_icon.empty() ? "default" : peer_icon;
        std::vector<uint8_t> pl;
        pl.push_back(role);
        net::le_write_u64(pl, seed);
        pl.push_back((uint8_t)std::min<size_t>(my.size(), 255));
        pl.insert(pl.end(), my.begin(), my.begin() + std::min<size_t>(my.size(), 255));
        pl.push_back((uint8_t)std::min<size_t>(peer.size(), 255));
        pl.insert(pl.end(), peer.begin(), peer.begin() + std::min<size_t>(peer.size(), 255));
        pl.push_back((uint8_t)std::min<size_t>(uuid.size(), 255));
        pl.insert(pl.end(), uuid.begin(), uuid.begin() + std::min<size_t>(uuid.size(), 255));
        pl.push_back(c->ch && c->ch->ranked ? 1 : 0);
        auto fr = net::build_frame(net::MsgType::MATCH_FOUND, pl);
        return queue_send(c, fr.data(), fr.size());
    }

    // ── 로비(READY 핸드셰이크) ───────────────────────────────────────────────
    void on_lobby(Conn* c) {
        Channel* ch = c->ch;
        if (!ch) return;
        Conn* peer = c->is_a ? ch->b : ch->a;

        if (c->rx.size() > kMaxLobbyBufBytes) {
            close_conn(c, "로비 버퍼 초과");
            return;
        }

        // READY/QUEUE_CANCEL 만 소비한다. 게임 프레임을 만나면 멈추고 rx 에 남겨
        // 포워딩 단계가 그대로 이어받는다.
        while (c->rx.size() >= 6 && !c->ready) {
            const uint16_t len = (uint16_t)c->rx[0] | ((uint16_t)c->rx[1] << 8);
            if ((size_t)len > net::kMaxPayloadBytes + 1u) {
                close_conn(c, "로비 프레임 길이 초과");
                return;
            }
            const size_t total = 2u + (size_t)len + 4u;
            if (c->rx.size() < total) break;      // 미완성 — 더 기다린다
            if (len < 1) { c->rx.erase(c->rx.begin(), c->rx.begin() + total); continue; }

            const uint8_t type = c->rx[2];
            if (type != (uint8_t)net::MsgType::READY &&
                type != (uint8_t)net::MsgType::QUEUE_CANCEL) {
                break;   // 게임 프레임 — 포워딩으로 넘긴다
            }
            const size_t payload_len = (size_t)len - 1u;
            const uint32_t chk  = net::le_read_u32(c->rx.data() + 2u + len);
            const uint32_t calc = payload_len == 0 ? 0u
                                : net::fnv1a32(c->rx.data() + 3, payload_len);
            if (chk != calc) { c->rx.erase(c->rx.begin(), c->rx.begin() + total); continue; }

            const bool is_ready = (type == (uint8_t)net::MsgType::READY);
            if ((is_ready && (payload_len != 1 || c->rx[3] > 1)) ||
                (!is_ready && payload_len != 0)) {
                close_conn(c, "로비 제어 메시지 형식 위반");
                return;
            }
            const uint8_t v = is_ready ? c->rx[3] : 0;
            c->rx.erase(c->rx.begin(), c->rx.begin() + total);

            if (!is_ready || v == 0) {           // 취소/거절 — 상대에게 알리고 종료
                if (peer && peer->stage != Stage::Dead) {
                    std::vector<uint8_t> pl{0};
                    auto fr = net::build_frame(net::MsgType::READY, pl);
                    queue_send(peer, fr.data(), fr.size());
                }
                close_conn(c, "로비에서 취소/거절");
                return;
            }
            // READY(1) — 상대에게 전달
            c->ready = true;
            if (peer && peer->stage != Stage::Dead) {
                std::vector<uint8_t> pl{1};
                auto fr = net::build_frame(net::MsgType::READY, pl);
                if (!queue_send(peer, fr.data(), fr.size())) {
                    close_conn(peer, "READY 전달 실패");
                    return;
                }
            }
        }

        if (ch->a && ch->b && ch->a->ready && ch->b->ready) begin_forwarding(ch);
    }

    // 두 연결과 경기 상태를 함께 넘긴다. 경기 내부는 한 루프가 소유하고,
    // 전역 예산/통계/서비스의 동기화는 별도로 유지한다.
    void begin_forwarding(Channel* ch) {
        Conn* a = ch->a; Conn* b = ch->b;
        if (!a || !b) return;
        ch->started = true;

        if (!shards_.empty()) {
            // 인계 실패를 부분 추출 뒤에 발견하지 않도록 소유 관계부터 확인한다.
            auto ia = conns_.find(a), ib = conns_.find(b);
            auto ic = channels_.find(ch->match_id);
            if (a == b || ia == conns_.end() || ib == conns_.end() ||
                ic == channels_.end() || ic->second.get() != ch)
                throw std::logic_error("invalid match ownership before handoff");
            RelayLoop* target = shards_[next_shard_ % shards_.size()];
            ++next_shard_;
            if (!reactor_->remove(a->fd) || !reactor_->remove(b->fd)) {
                abort_unstarted_match(ch, "샤드 인계 전 등록 해제 실패");
                return;
            }
            timers_.cancel(a);
            timers_.cancel(b);
            auto na = conns_.extract(ia);
            auto nb = conns_.extract(ib);
            auto nc = channels_.extract(ic);
            if (!target->hand_off(na.mapped(), nb.mapped(), nc.mapped())) {
                // 노드와 pointee를 보존한 채 원래 소유자에게 복구한다. 재시도 큐는
                // 만들지 않는다. 용량/종료 거절은 이 경기만 무효화하고 정리한다.
                conns_.insert(std::move(na));
                conns_.insert(std::move(nb));
                channels_.insert(std::move(nc));
                abort_unstarted_match(ch, "샤드 인계 거절");
            }
            return; // 성공 후 a/b/ch를 읽지 않는다. 샤드가 이미 해제할 수 있다.
        }

        const TimePoint now = Clock::now();
        for (Conn* c : {a, b}) {
            c->stage = Stage::Forward;
            c->last_activity = now;
            // 버킷은 이어 간다. 예전에는 여기서 토큰을 무조건 만충으로 되돌렸는데,
            // 그러면 룸/로비에서 이미 버스트를 다 태운 연결이 포워딩 시작과 동시에
            // 가득 찬 버킷을 한 번 더 받아 연결당 실효 버스트가 두 배가 된다(실측:
            // 로비에서 924 KB 를 2ms 만에 태운 뒤 READY 를 보내면 포워딩에서 1,047 KB
            // 가 더 통과 — 합계 1.88 MiB, 천장 1 MiB 의 1.88배). 단계가 바뀐다고 그
            // 연결이 다른 연결이 되는 것은 아니므로 흐른 시간만큼만 채운다. 버킷이
            // 시간으로만 차야 상한이 하나의 값으로 남는다.
            refill_tokens(c, now);
            // pause 상한의 시계는 여기서 출발시킨다. 상한은 "포워딩 중에 상대가
            // 몇 초 동안 아무것도 안 빼냈나" 를 재는 것이므로, 매치가 시작되는
            // 이 자리가 기산점이다. 특히 샤드 인계에서는 이 자리가 새 루프의
            // 출발점이라, 룸 단계에서 멈춰 세워진 채 넘어온 연결도 인계 직후에
            // 곧바로 상한에 걸리지 않고 온전한 유예를 받는다.
            c->tx_drained_at = now;
            timers_.arm(c, now + idle_timeout());
        }
        RLOG_INFO("[relay] match=" << ch->match_id << " uuid=" << ch->match_uuid
                  << " forwarding 시작");
        // 로비에서 남은 바이트(READY 이후 도착한 게임 프레임)를 지금 흘려보낸다.
        if (!a->drain_then_close && !a->rx.empty()) on_forward(a);
        if (alive(b) && !b->drain_then_close && !b->rx.empty()) on_forward(b);
    }

    // ── 포워딩 ───────────────────────────────────────────────────────────────
    // 클라이언트가 서버 전용 프레임을 올려보냈다. 연결당 한 줄만 남긴다 —
    // 프레임마다 찍으면 위조 프레임을 쏟아붓는 것만으로 로그를 밀어낼 수 있고,
    // 그건 이 결함을 고치면서 새로 만드는 또 하나의 값싼 공격이다.
    void note_server_only(Conn* c, uint8_t type) {
        if (c->warned_server_only) return;
        c->warned_server_only = true;
        RLOG_WARN("[relay] 서버 전용 프레임을 클라이언트가 보내 폐기 type="
                  << (int)type << " (이 연결의 이후 위반은 조용히 버린다)"
                  << ident_of(c));
    }

    // unranked 포워딩. 프레임 경계만 훑어 서버 전용 프레임을 버리고, 통과한
    // 프레임들은 "붙어 있는 구간째로" 한 번에 민다. 소스 경계 오류와 대상 송신 실패를 구별한다.
    //
    // 왜 이 모양인가. 예전 이 경로는 받은 바이트를 그대로 흘려보냈고(프레임당
    // 0.035µs), 그래서 클라이언트가 위조한 S→C 프레임도 그대로 나갔다. 거르려면
    // 경계를 알아야 하는데, 랭크드 경로를 그대로 가져다 쓰면 프레임당 2.67µs —
    // 70배다. 다만 그 70배의 내역은 경계 판정이 아니다. 랭크드가 프레임마다
    // 하는 일은 넷이다: 체크섬 계산(페이로드 전체를 훑는다), 페이로드 파싱,
    // 버퍼 머리에서의 erase(O(n) 이동), 그리고 프레임당 send 한 번.
    //
    // 여기서는 그 넷을 전부 피한다. 읽는 것은 헤더 3바이트뿐이고(LEN 2 + TYPE 1),
    // 체크섬은 계산하지 않으며(서버 전용인지 판단하는 데 필요 없다), 통과한
    // 프레임은 복사하지 않고 구간의 끝만 늘렸다가 배치 끝에 한 번 send 하고,
    // erase 도 배치당 한 번이다. rx 가 이미 누적 버퍼라 별도 복사도 없다. 위조가
    // 없는 정상 트래픽에서 늘어나는 것은 프레임당 헤더 세 바이트를 읽는 비용뿐이다.
    // (위의 두 숫자는 이 저장소의 기존 측정치다. 이 구현을 다시 잰 값은 아니다 —
    // 벤치 python/tools/relay_shard_bench.py 는 Linux 전용이라 배포 대상에서
    // 돌려 확인해야 한다.)
    //
    // 대가가 없지는 않다. 잘린 프레임의 꼬리를 다음 읽기까지 들고 있어야 하므로
    // (경계를 모르면 거를 수 없다) 세그먼트 경계에 걸린 프레임은 예전보다 한 번
    // 늦게 나간다. 랭크드 경로가 이미 그렇게 동작하고 있고, 락스텝 프레임은 수십
    // 바이트라 한 세그먼트에 통째로 들어오는 것이 보통이다. 안전을 위해 이 정도는
    // 낸다 — 거르지 않는 빠른 경로는 "빠르다" 가 아니라 "신뢰 경계가 없다" 다.
    enum class ForwardScreenResult { ok, protocol_error, send_failed };

    ForwardScreenResult forward_screened(Conn* c, Conn* peer, Channel* ch) {
        size_t pos  = 0;   // 경계 판정이 끝난 위치
        size_t sent = 0;   // 여기까지는 보냈거나(통과) 버렸다(위반)

        while (c->rx.size() - pos >= 2) {
            const uint8_t* p   = c->rx.data() + pos;
            const uint16_t len = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
            if ((size_t)len > net::kMaxPayloadBytes + 1u) {
                // Do not treat a future recv as a resynchronization boundary.
                // The caller closes the source, not the destination.
                RLOG_WARN("[relay] match=" << ch->match_id
                          << " uuid=" << ch->match_uuid
                          << " 과대 프레임 — 연결 종료");
                return ForwardScreenResult::protocol_error;
            }
            const size_t total = 2u + (size_t)len + 4u;
            if (c->rx.size() - pos < total) break;   // 미완성 — 뒤를 기다린다
            // len < 1 은 타입 바이트조차 없는 프레임이라 판정 대상이 아니다.
            // 예전처럼 그대로 흘려보낸다(구간에 남겨 둔다) — 무해하고, 여기서
            // 정책을 새로 만들면 거르기와 무관한 동작 변화가 섞인다.
            if (len >= 1 && net::is_server_only_type(p[2])) {
                if (pos > sent &&
                    !queue_send(peer, c->rx.data() + sent, pos - sent)) return ForwardScreenResult::send_failed;
                note_server_only(c, p[2]);
                sent = pos + total;                  // 이 프레임만 건너뛴다
            }
            pos += total;
        }
        if (pos > sent && !queue_send(peer, c->rx.data() + sent, pos - sent))
            return ForwardScreenResult::send_failed;
        if (pos)   c->rx.erase(c->rx.begin(), c->rx.begin() + pos);
        return ForwardScreenResult::ok;
    }

    void on_forward(Conn* c) {
        Channel* ch = c->ch;
        if (!ch) return;
        Conn* peer = c->is_a ? ch->b : ch->a;
        timers_.arm(c, Clock::now() + idle_timeout());

        if (!ch->ranked) {
            // unranked: 경계는 훑되 내용은 보지 않는다 — 서버 전용 프레임만
            // 걸러내고 나머지는 원본 바이트 그대로 흘려보낸다.
            if (!peer) { c->rx.clear(); return; }
            if (!c->rx.empty()) {
                const auto result = forward_screened(c, peer, ch);
                if (result == ForwardScreenResult::protocol_error) {
                    close_conn(c, "포워딩 프레임 경계 위반");
                    return;
                }
                if (result == ForwardScreenResult::send_failed) {
                    close_conn(peer ? peer : c, "전달 실패");
                    return;
                }
            }
            return;
        }

        // ranked: MATCH_SUMMARY 만 가로채고 나머지는 원본 바이트 그대로 전달한다.
        size_t consumed = 0;
        while (c->rx.size() - consumed >= 2) {
            const uint8_t* p = c->rx.data() + consumed;
            const size_t avail = c->rx.size() - consumed;
            const uint16_t len = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
            if ((size_t)len > net::kMaxPayloadBytes + 1u) {
                RLOG_WARN("[relay] match=" << ch->match_id
                          << " uuid=" << ch->match_uuid
                          << " 과대 프레임 — 연결 종료");
                if (ch->verified) ch->verified->invalidate();
                close_conn(c, "포워딩 프레임 경계 위반");
                return;
            }
            const size_t total = 2u + (size_t)len + 4u;
            if (avail < total) break;
            if (len < 1) { consumed += total; continue; }

            if (p[2] == uint8_t(net::MsgType::INPUT) || p[2] == uint8_t(net::MsgType::SEED)) {
                const size_t length = len - 1u;
                const auto checksum = net::le_read_u32(p + 2u + len);
                if (checksum != (length ? net::fnv1a32(p + 3, length) : 0u)) ch->verified->invalidate();
                else ch->verified->observe(c->is_a ? 1 : 2, static_cast<net::MsgType>(p[2]), p + 3, length);
            }
            if (p[2] == (uint8_t)net::MsgType::MATCH_SUMMARY) {
                const size_t payload_len = (size_t)len - 1u;
                const uint32_t chk  = net::le_read_u32(p + 2u + len);
                const uint32_t calc = payload_len == 0 ? 0u : net::fnv1a32(p + 3, payload_len);
                Summary s{};
                if (chk == calc && parse_summary(p + 3, payload_len, s)) {
                    auto& slot = c->is_a ? ch->sumA : ch->sumB;
                    if (!slot) slot = s;
                    RLOG_DEBUG("[relay] match=" << ch->match_id
                               << " uuid=" << ch->match_uuid << " MATCH_SUMMARY from "
                               << (c->is_a ? "A" : "B")
                               << " player_id=" << c->player_id
                               << " won=" << (int)s.won);
                }
                consumed += total;   // 가로챔 — 상대에게 보내지 않는다
                continue;
            }
            if (net::is_server_only_type(p[2])) {
                note_server_only(c, p[2]);
                consumed += total;   // 버림 — 상대에게 보내지 않는다
                continue;
            }
            if (!peer) {
                consumed += total;
                continue;
            }
            if (!queue_send(peer, p, total)) {
                close_conn(peer, "전달 실패");
                return;
            }
            consumed += total;
        }
        if (consumed) c->rx.erase(c->rx.begin(), c->rx.begin() + consumed);

        if (ch->sumA && ch->sumB && !ch->summary_handled) finalize_ranked(ch);
    }

    // ── 만기 ─────────────────────────────────────────────────────────────────
    void on_timeout(Conn* c) {
        if (c->drain_then_close) {
            close_conn(c, "최종 통지 배수 기한");
            return;
        }
        switch (c->stage) {
            case Stage::FirstFrame: close_conn(c, "첫 프레임 타임아웃"); break;
            case Stage::Room:       close_conn(c, "룸 대기 타임아웃");   break;
            case Stage::Lobby:
                // 짝이 잡힌 뒤 끝내 READY 를 보내지 않은 쪽에만 값을 매긴다.
                // READY 를 이미 보내고 상대를 기다리다 함께 걷히는 사람은 피해자
                // 이므로 세지 않는다 — 세면 정확히 반대로 동작한다.
                //
                // 두 사람을 여기서 함께 판정해야 한다. start_match 가 양쪽에 같은
                // 데드라인을 걸어 두 만기가 한 배치에 나오는데, 먼저 처리된 쪽의
                // close_conn 이 close_channel_survivor 로 상대를 그 자리에서
                // 닫아 버려서 상대의 on_timeout 은 alive() 가드에 걸려 아예 돌지
                // 않는다. 그래서 자기 것만 청구하면 매치당 최대 한 번만 청구되고,
                // 그 한 번은 힙이 어느 쪽을 먼저 꺼냈는지가 정한다 — 큐에 먼저 선
                // 사람이 먼저 나오는 경향이라 보통 READY 를 보낸 피해자가 걸리고,
                // 정작 침묵한 쪽은 청구되지 않는다. 그러면 이 예산은 있으나 마나다.
                charge_lobby_no_shows(c);
                close_conn(c, "로비 타임아웃");
                break;
            case Stage::Forward: {
                if (c->read_paused) {
                    Conn* peer = feeder_of(c);
                    // Read 중지는 Write 중지가 아니다. 양쪽이 read_paused여도
                    // 쓰기 준비성으로 배수가 진행되면 정체 시계를 연장할 수 있다.
                    if (peer && peer->stage == Stage::Forward) {
                        const TimePoint now = Clock::now();
                        const TimePoint from = (peer->tx_drained_at > c->paused_since)
                                                   ? peer->tx_drained_at
                                                   : c->paused_since;
                        const TimePoint due = from + kMaxPauseDuration;
                        if (now < due) {
                            timers_.arm(c, due);
                            break;
                        }
                        close_conn(peer, "백프레셔 상한 초과 (송신 진행 없음)");
                        break;
                    }
                    close_conn(c, "백프레셔 중 상대 소멸");
                    break;
                }
                close_conn(c, "idle 타임아웃");
                break;
            }
            default: break;
        }
    }

    // ── finalize ─────────────────────────────────────────────────────────────
    // Stop receiving new work, retain FIFO output, and bound graceful teardown.
    void drain_and_close(Conn* c) {
        if (!alive(c) || c->drain_then_close) return;
        c->drain_then_close = true;
        if (c->tx.empty()) { close_conn(c, "최종 통지 배수 완료"); return; }
        c->read_paused = true;
        if (!reactor_->modify(c->fd, net::kWrite, c)) {
            close_conn(c, "최종 통지 쓰기 관심 실패");
            return;
        }
        c->want_write = true;
        timers_.arm(c, Clock::now() + kFinalNoticeDrain);
    }

    // Queue notification before beginning bounded graceful peer-loss teardown.
    void close_channel_survivor(Channel* ch, const char* why) {
        (void)why;
        Conn* s = ch->a ? ch->a : ch->b;
        if (!alive(s) || s->drain_then_close) return;
        if (s->stage == Stage::Lobby) {
            std::vector<uint8_t> pl{0};
            auto fr = net::build_frame(net::MsgType::READY, pl);
            queue_send(s, fr.data(), fr.size());
        }
        drain_and_close(s);
    }

    void on_channel_peer_lost(Channel* ch) {
        if (ch->ranked && ch->started) finalize_ranked(ch);
    }

    void finalize_ranked(Channel* ch) {
        if (ch->summary_handled || ch->finalize_inflight) return;
        ch->summary_handled = true;
        const auto result = ch->verified->result();
        ch->result_status = result.status;
        if (result.status != net::ResultStatus::Applied && result.status != net::ResultStatus::Draw) {
            send_result_frames(ch, ch->a_elo, ch->a_elo, 0, ch->b_elo, ch->b_elo, 0);
            return;
        }
        const std::optional<int64_t> winner = result.winner == 1 ? std::optional<int64_t>(ch->a_id)
            : result.winner == 2 ? std::optional<int64_t>(ch->b_id) : std::nullopt;
        post_result(ch, winner, result.score_a, result.score_b, result.lines_a, result.lines_b, result.duration_s);
    }

    // meta POST 는 블로킹이라 워커로 뺀다. 결과 프레임 송신은 루프가 한다.
    void post_result(Channel* ch, std::optional<int64_t> winner,
                     int sa, int sb, int la, int lb, int dur) {
        if (!meta_) return;
        ch->finalize_inflight = true;
        const uint32_t mid = ch->match_id;
        meta::client::MetaClient* meta = meta_;
        const std::string uuid = ch->match_uuid;
        const int64_t aid = ch->a_id, bid = ch->b_id;

        const bool queued = offload_->submit(
            [this, meta, uuid, aid, bid, winner, sa, sb, la, lb, dur, mid]() -> Offload::Cont {
                auto res = meta->post_match(uuid, aid, bid, winner, sa, sb, la, lb, dur);
                return [this, mid, res]() { on_result_saved(mid, res); };
            }, [this, mid] {
                RLOG_WARN("[relay] match=" << mid << " 결과 저장 작업 예외");
                on_result_saved(mid, std::nullopt);
            });
        if (!queued) {
            // 제출 거절도 같은 실패 상태 전이로 처리해 대기 중인 상대 종료를 마친다.
            RLOG_WARN("[relay] match=" << mid << " uuid=" << uuid
                      << " 오프로드 종료/용량 상한 — meta 저장 제출 거절");
            on_result_saved(mid, std::nullopt);
        }
    }

    void on_result_saved(uint32_t match_id,
                         std::optional<meta::client::MatchResult> res) {
        auto it = channels_.find(match_id);
        if (it == channels_.end()) return;
        Channel* ch = it->second.get();
        ch->finalize_inflight = false;
        if (res) {
            send_result_frames(ch, res->a.elo_before, res->a.elo_after, res->a.delta,
                                   res->b.elo_before, res->b.elo_after, res->b.delta);
            RLOG_INFO("[relay] match=" << match_id << " uuid=" << ch->match_uuid
                      << " meta 저장 완료");
        } else {
            ch->result_status = net::ResultStatus::SaveFailed;
            send_result_frames(ch, ch->a_elo, ch->a_elo, 0, ch->b_elo, ch->b_elo, 0);
            RLOG_WARN("[relay] match=" << match_id << " uuid=" << ch->match_uuid
                      << " meta POST 실패 — delta=0");
        }
        // 결과를 보낸 지금이 남은 쪽을 닫을 자리다. 상대가 이미 사라졌을 때
        // close_conn 이 여기로 미뤄 둔 일이다.
        if (ch->close_survivor_pending) {
            ch->close_survivor_pending = false;
            close_channel_survivor(ch, "상대 이탈");
        }
    }

    // Results share the connection FIFO with forwarded bytes. A partial send
    // leaves its suffix in tx; sending through a copied socket would skip tx.
    void send_result_frames(Channel* ch, int ab, int aa, int ad, int bb, int ba, int bd) {
        auto frA = build_match_result(ab, aa, ad, ch->result_status);
        auto frB = build_match_result(bb, ba, bd, ch->result_status);
        ch->delivering_result = true;
        if (ch->disconnect_side != 1 && alive(ch->a))
            queue_send(ch->a, frA.data(), frA.size());
        if (ch->disconnect_side != 2 && alive(ch->b))
            queue_send(ch->b, frB.data(), frB.size());
        ch->delivering_result = false;
        // A send error can close one side recursively while both notifications
        // are being queued. Defer survivor teardown until the other is queued.
        if (ch->close_survivor_pending && !ch->finalize_inflight) {
            ch->close_survivor_pending = false;
            close_channel_survivor(ch, "결과 송신 중 상대 이탈");
        }
    }

    // ── 종료 ─────────────────────────────────────────────────────────────────
    // 서버 정지는 플레이어 이탈과 다르다. 신규 승패를 만들지 않고 자원만 반환한다.
    void discard_on_shutdown(Conn* c) {
        if (c->stage != Stage::Dead) {
            c->stage = Stage::Dead;
            g_conn_count.fetch_sub(1, std::memory_order_relaxed);
        }
        release_tx(c);
        reactor_->remove(c->fd);
        timers_.cancel(c);
        if (c->auth_cancel) c->auth_cancel->store(true, std::memory_order_release);
        c->handshake_slot.reset();
        c->session_slot.reset();
        c->lease.reset();
        net::tcp_close(c->sock);
    }

    void shutdown() {
        RLOG_INFO("[relay] shutting down...");
        std::vector<Handoff> pending;
        {
            std::lock_guard<std::mutex> lk(inbox_mu_);
            inbox_accepting_ = false;
            pending.swap(inbox_);
        }
        // close와 같은 mutex로 공개 경계를 닫았다. 이후 인계는 앞단이 돌려받는다.
        for (auto& h : pending) {
            discard_on_shutdown(h.a.get());
            discard_on_shutdown(h.b.get());
            g_match_count.fetch_sub(1, std::memory_order_relaxed);
        }
        pending.clear();
        // 이미 제출된 결과 저장은 마치고 continuation까지 적용한다.
        offload_->shutdown();
        std::vector<Offload::Cont> conts;
        offload_->drain(conts);
        for (auto& c : conts) c();
        for (auto& [ptr, up] : conns_) discard_on_shutdown(up.get());
        g_match_count.fetch_sub(channels_.size(), std::memory_order_relaxed);
        conns_.clear();
        channels_.clear();
        rooms_.clear();
        queue_.clear();
        dying_.clear();
        pending_auth_.clear();
        pending_auth_by_ip_.clear();
        pending_auth_ip_of_.clear();
        net::tcp_close(listen_);
        RLOG_INFO("[relay] done");
    }

    meta::client::MetaClient* meta_ = nullptr;
    std::string meta_note_;

    std::unique_ptr<net::Reactor> reactor_;
    std::unique_ptr<Offload>      offload_;
    TimerQueue                    timers_;

    net::TcpSocket listen_;
    char           listen_token_ = 0;
    // 리스너를 fd 고갈로 내려 둔 상태인가, 그리고 언제 다시 올릴 것인가.
    bool           accept_paused_ = false;
    TimePoint      accept_rearm_at_{};
    bool           is_front_ = false;   // 리스너를 가진 루프 — 상태 줄 담당
    TimePoint      next_stats_{};       // epoch = 아직 한 번도 안 찍음

    std::unordered_map<Conn*, std::unique_ptr<Conn>>     conns_;
    std::unordered_map<uint32_t, std::unique_ptr<Channel>> channels_;
    std::unordered_map<std::string, std::unique_ptr<Room>>  rooms_;
    std::deque<Conn*>          queue_;
    std::vector<Conn*>         dying_;
    std::unordered_set<uint32_t> pending_auth_;
    // 대기 왕복의 주소별 몫. Conn 이 먼저 사라져도 정확히 한 번 반납해야 하므로
    // "어느 연결이 어느 주소로 셌는지" 를 따로 들고 있는다 — 반납할 때 Conn 을
    // 다시 찾아 c->ip 를 읽는 방식은 이미 사라진 뒤라 쓸 수 없다.
    std::unordered_map<std::string, size_t> pending_auth_by_ip_;
    std::unordered_map<uint32_t, std::string> pending_auth_ip_of_;

    // 샤딩. shards_ 는 앞단만 채운다(샤드에서는 비어 있어 재인계가 일어나지 않는다).
    std::vector<RelayLoop*> shards_;
    size_t                  shard_index_ = 0;
    size_t                  next_shard_  = 0;
    std::mutex              inbox_mu_;
    std::vector<Handoff>    inbox_;
    static constexpr size_t kMaxPendingHandoffs = 256;
    bool inbox_accepting_ = true; // inbox_mu_로만 접근한다.

    MonotonicId conn_ids_;
    MonotonicId match_ids_;
    // match seed 는 노출되는 값이라 스트림을 두지 않는다 (match_seed.h).
    relay::MatchSeedSource seed_src_;

};

} // namespace
} // namespace relay

namespace {

// 숫자 인자 파싱. std::stoi 는 숫자가 아닌 입력에 예외를 던지는데, 여기서 잡지
// 않으면 terminate 로 죽어 "std::invalid_argument" 스택 덤프만 남는다. 오타 하나
// 든 systemd 유닛이 그런 식으로 죽으면 운영자는 무엇이 틀렸는지 알 수 없다.
// 스레드 모델(server/main.cpp)이 from_chars 로 이미 이렇게 하고 있어, 두 바이너리
// 의 잘못된 입력 처리도 같은 모양이 된다. 부분 파싱("12abc")도 거절한다 —
// from_chars 가 멈춘 위치가 끝이 아니면 입력 전체가 숫자가 아니었다는 뜻이다.
bool parse_int_arg(const std::string& s, const char* what, int lo, int hi, int& out)
{
    int value = 0;
    const auto* first = s.data();
    const auto* last  = s.data() + s.size();
    const auto  res   = std::from_chars(first, last, value);
    if (res.ec != std::errc{} || res.ptr != last) {
        RLOG_ERROR("[relay] " << what << " 는 정수여야 합니다: " << s);
        return false;
    }
    if (value < lo || value > hi) {
        RLOG_ERROR("[relay] " << what << " 는 " << lo << ".." << hi
                   << " 범위여야 합니다: " << value);
        return false;
    }
    out = value;
    return true;
}

} // namespace

int main(int argc, char** argv) {
    uint16_t port = 7777;
    int loops = 1;                      // 1 = 단일 루프(앞단이 포워딩까지)
    std::string meta_url, meta_secret;

    // 환경변수 먼저, 인자 나중 — systemd 유닛에 기본값을 박아 두고 조사할 때만
    // 명령줄로 덮어쓰는 흐름이 자연스럽다. 잘못된 값은 조용히 무시하지 않고
    // 알린 뒤 기본값을 쓴다(기동은 막지 않는다 — 로그 설정 하나로 서버가 안
    // 뜨는 것이 더 나쁜 실패다).
    if (const char* env = std::getenv("TETRIS_RELAY_LOG_LEVEL")) {
        relay::LogLevel lv{};
        if (relay::parse_log_level(env, lv)) relay::set_log_level(lv);
        else RLOG_WARN("[relay] TETRIS_RELAY_LOG_LEVEL 값을 알 수 없어 무시합니다: "
                       << env);
    }

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) {
                RLOG_ERROR("[relay] " << what << " 인자 누락");
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--port") {
            int n = 0;
            if (!parse_int_arg(next("--port"), "--port", 1, 65535, n)) return 2;
            port = (uint16_t)n;
        }
        else if (a == "--loops") {
            int n = 0;
            if (!parse_int_arg(next("--loops"), "--loops", 1, 256, n)) return 2;
            loops = n;
        }
        else if (a == "--trust-loopback-proxy") relay::g_gateway_ip = true;
        else if (a == "--loopback-only") relay::g_loopback_only = true;
        else if (a == "--meta")        meta_url = next("--meta");
        else if (a == "--meta-secret") meta_secret = next("--meta-secret");
        else if (a == "--max-sessions-per-ip") {
            int n = 0;
            if (!parse_int_arg(next("--max-sessions-per-ip"),
                               "--max-sessions-per-ip", 1, 100000, n)) return 2;
            relay::IpAdmission::set_session_limit((size_t)n);
        }
        else if (a == "--max-conns") {
            int n = 0;
            if (!parse_int_arg(next("--max-conns"),
                               "--max-conns", 2, 1000000, n)) return 2;
            relay::g_max_conns = (size_t)n;
        }
        else if (a == "--max-tx-mib") {
            int n = 0;
            if (!parse_int_arg(next("--max-tx-mib"),
                               "--max-tx-mib", 1, 65536, n)) return 2;
            relay::g_tx_budget = (size_t)n * 1024u * 1024u;
        }
        else if (a == "--max-pending-auth") {
            int n = 0;
            if (!parse_int_arg(next("--max-pending-auth"),
                               "--max-pending-auth", 1, 100000, n)) return 2;
            relay::g_max_pending_auth = (size_t)n;
        }
        else if (a == "--log-level") {
            const std::string v = next("--log-level");
            relay::LogLevel lv{};
            if (!relay::parse_log_level(v, lv)) {
                RLOG_ERROR("[relay] --log-level 은 error|warn|info|debug 여야 합니다: "
                           << v);
                return 2;
            }
            relay::set_log_level(lv);
        }
        else if (a == "--stats-interval-sec") {
            int n = 0;
            if (!parse_int_arg(next("--stats-interval-sec"),
                               "--stats-interval-sec", 0, 86400, n)) return 2;
            relay::g_stats_interval_sec = n;
        }
        else if (a == "--ipv6-prefix") {
            int n = 0;
            // 하한 32: 그보다 넓히면 서로 무관한 조직·ISP 가 한 버킷에 묶여
            // 한쪽이 다른 쪽을 굶긴다. 상한 128: 주소 단위(= 묶지 않음)이며,
            // IPv6 에서 상한을 사실상 끄는 값이므로 고를 수는 있게 두되
            // 기본값으로 두지는 않는다.
            if (!parse_int_arg(next("--ipv6-prefix"),
                               "--ipv6-prefix", 32, 128, n)) return 2;
            relay::g_ipv6_prefix_bits = n;
        }
        else if (a == "--idle-timeout-sec") {
            int n = 0;
            // 하한이 1인 이유: 0 은 "끄기" 가 아니라 "즉시 만기" 이고, 그러면
            // 포워딩에 들어서자마자 전부 끊긴다. 끄는 값을 따로 두지도 않았다 —
            // 유휴 회수는 이 서버가 fd 와 per-IP 세션 슬롯과 매치 슬롯을 되찾는
            // 유일한 경로라, 끄는 선택지 자체가 있으면 안 된다.
            if (!parse_int_arg(next("--idle-timeout-sec"),
                               "--idle-timeout-sec", 1, 3600, n)) return 2;
            relay::g_idle_timeout_sec = n;
        }
        else if (a == "--lobby-timeout-sec") {
            int n = 0;
            // 하한 1 의 이유는 위와 같다 — 0 은 끄기가 아니라 즉시 만기다.
            if (!parse_int_arg(next("--lobby-timeout-sec"),
                               "--lobby-timeout-sec", 1, 3600, n)) return 2;
            relay::g_lobby_timeout_sec = n;
        }
        else if (a == "-h" || a == "--help") {
            std::cout <<
                "Usage: tetris_relay_reactor [--port N] [--loops N] [--meta URL]\n"
                "                            [--meta-secret S] [--max-sessions-per-ip N]\n"
                "                            [--max-conns N] [--max-tx-mib N]\n"
                "                            [--max-pending-auth N]\n"
                "                            [--log-level L] [--stats-interval-sec N]\n"
                "                            [--idle-timeout-sec N] [--ipv6-prefix N]\n"
                "                            [--lobby-timeout-sec N]\n"
                "  이벤트 루프(epoll/IOCP) 릴레이. 큐 경로와 커스텀 룸 경로를 모두 지원.\n"
                "\n"
                "  --loops N   루프 스레드 수 (기본 1). 앞단 루프 하나가 accept·인증·큐·\n"
                "              룸·로비를 전부 소유하고, 포워딩은 샤드 (N-1)개가 나눠 갖는다.\n"
                "              앞단은 샤드가 하나라도 있으면 포워딩을 전부 넘기고 자기는\n"
                "              하지 않으므로 포워딩의 실효 병렬도는 loops-1 이다. 그래서\n"
                "              --loops 2 는 --loops 1 과 일꾼 수가 같아 이득이 없고,\n"
                "              릴레이가 이를 단일 루프로 낮춰 실행한다. 실제로 나누려면 3 이상.\n"
                "              소켓을 루프 사이로 옮길 수 없는 백엔드(Windows IOCP)에서는\n"
                "              값과 무관하게 단일 루프로 실행한다.\n"
                "  --max-sessions-per-ip N\n"
                "              한 주소가 연결 수명 동안 붙들 수 있는 동시 연결 수\n"
                "              (기본 " << relay::kMaxSessionsPerIp << "). 인증이 끝나면 반납하는 per-IP 핸드셰이크\n"
                "              예산(" << relay::kMaxHandshakesPerIp << ")과는 별개로 검사한다.\n"
                "  --max-conns N\n"
                "              프로세스 전체 동시 연결 상한 (기본 "
                                    << relay::kDefaultMaxConns << "). 먼저 오는 것은\n"
                "              보통 이 상한이 아니라 루프 포화이며, 그때 늘릴 것은\n"
                "              --loops 다. 이 값은 fd 를 지키는 마지막 방어선이다.\n"
                "  --max-tx-mib N\n"
                "              보류 송신의 프로세스 전체 예산, MiB (기본 "
                                    << relay::kDefaultTxBudget / (1024 * 1024) << ").\n"
                "              연결당 상한만으로는 메모리가 --max-conns 와 곱해져\n"
                "              천장이 조용히 따라 오른다. 이 예산이 그 곱셈을 끊는다 —\n"
                "              넘기면 그 순간 넘긴 연결을 끊는다.\n"
                "  --max-pending-auth N\n"
                "              meta 인증 왕복을 동시에 몇 명까지 기다리게 할지 (기본 "
                                    << relay::kDefaultMaxPendingAuth << ").\n"
                "              끊긴 연결의 인증 작업은 취소되므로 이 수는 아직 살아서\n"
                "              기다리는 사람만 센다. 넘기면 세우는 대신 사유를 밝히고\n"
                "              거절한다 — meta 가 느릴수록 낮게 잡아야 줄이 짧아진다.\n"
                "  --trust-loopback-proxy     Require IP preface from a local WSS gateway.\n"
                "  --loopback-only  Bind only 127.0.0.1 behind WSS.\n"
                "  --meta-secret S\n"
                "              meta 와 공유하는 secret. **인자로 주면 ps 와\n"
                "              /proc/<pid>/cmdline 에 그대로 드러난다** — 같은 호스트의\n"
                "              다른 사용자가 읽을 수 있다. 환경변수 TETRIS_RELAY_SECRET\n"
                "              을 쓰면 그 노출이 없고, 이 인자가 없을 때 그 값을 쓴다.\n"
                "              systemd 배포는 EnvironmentFile 로 주므로 이미 안전하다.\n"
                "  --log-level L\n"
                "              error|warn|info|debug (기본 info). 환경변수\n"
                "              TETRIS_RELAY_LOG_LEVEL 로도 정할 수 있고 이 인자가 이긴다.\n"
                "              info 는 거절·종료·매치 수명·주기 상태까지, debug 는\n"
                "              접속 하나하나와 인증·큐·룸 진행까지 남긴다. 포워딩\n"
                "              경로에는 어느 레벨에서도 로그가 없다.\n"
                "  --stats-interval-sec N\n"
                "              상태 한 줄의 주기, 초 (기본 "
                                    << relay::kDefaultStatsIntervalSec << ", 0=끔).\n"
                "              동시 연결·활성 매치·tx 예산 사용량과 최고 수위·사유별\n"
                "              거절 카운터를 한 줄에 낸다.\n"
                "  --ipv6-prefix N\n"
                "              per-IP 상한이 IPv6 주소를 묶는 접두사 길이 (기본 "
                                    << relay::kDefaultIpv6PrefixBits << ").\n"
                "              가입자 하나가 /64 를 통째로 받는 것이 표준이라, 주소\n"
                "              단위로 세면 per-IP 상한이 '주소를 바꾸는 수고' 로\n"
                "              격하되고 IPv6 에서 그 수고는 사실상 0 이다. /48·/56 을\n"
                "              받는 가입자에게서 남용이 실제로 오면 더 조일 수 있다.\n"
                "              IPv4 와 IPv4-mapped 주소는 이 값과 무관하게 주소 단위다.\n"
                "  --idle-timeout-sec N\n"
                "              포워딩 중 유휴 만기, 초 (기본 "
                                    << relay::kDefaultIdleTimeoutSec << ", 1..3600).\n"
                "              이 시간 동안 아무것도 주고받지 않은 매치를 걷어 fd 와\n"
                "              매치 슬롯을 되찾는다. 백프레셔로 멈춰 세운 연결은\n"
                "              유휴가 아니므로 예외지만, 양쪽이 서로를 멈춰 세운\n"
                "              페어는 이 만기에 회수한다. 끄는 값은 없다 — 회수 경로가\n"
                "              이것뿐이라 0 은 상한 없는 fd 점유와 같은 뜻이다.\n"
                "  --lobby-timeout-sec N\n"
                "              매칭 뒤 READY 를 기다리는 시간, 초 (기본 "
                                    << relay::kDefaultLobbyTimeoutSec << ", 1..3600).\n"
                "              이 시간 안에 양쪽 READY 가 오지 않으면 페어를 걷고,\n"
                "              그때 끝내 침묵한 쪽의 주소에 값을 매긴다. 낮추면 매칭\n"
                "              후 무응답에 대한 회귀 테스트를 벽시계 몇 초 안에 돌릴\n"
                "              수 있다 — 그것이 이 값을 상수에서 꺼낸 이유다.\n";
            return 0;
        }
        else {
            RLOG_ERROR("[relay] unknown or incomplete option: " << a);
            return 2;
        }
    }

    if (relay::g_gateway_ip && !relay::g_loopback_only) {
        RLOG_ERROR("--trust-loopback-proxy requires --loopback-only");
        return 2;
    }

    // --loops 2 는 아무것도 사지 못한다. 포워딩 일꾼 수가 loops-1 이므로
    // loops=2 의 일꾼은 1개 — 앞단이 직접 포워딩하는 loops=1 과 같은 수다.
    // 측정에서도 두 구성의 차이는 0.14%(374,360 vs 373,827 frames/s)로 오차
    // 범위였고, 늘어나는 것은 스레드 하나와 매치마다 도는 우편함 인계뿐이다.
    //
    // 거절(exit 2)이 아니라 1 로 낮추는 쪽을 골랐다: --loops 2 는 틀린 설정이
    // 아니라 무의미한 설정이고, 튜닝 값 하나 때문에 기동을 거부하면 이미 그
    // 인자를 박아 둔 배포·벤치 스크립트가 통째로 멈춘다. 낮춘 구성은 같은
    // 처리량에 스레드는 하나 적고 인계도 없으므로 엄격히 낫다. 다만 조용히
    // 넘어가면 사용자는 손해를 본 줄도 모르므로 이유를 찍는다.
    if (loops == 2) {
        RLOG_INFO("[relay] --loops 2 는 포워딩 일꾼이 1개로 --loops 1 과 같고"
                  " (실효 병렬도 = loops-1) 스레드와 매치 인계 비용만 늘어"
                  " 단일 루프로 실행합니다 — 실제로 나누려면 --loops 3 이상");
        loops = 1;
    }
    if (meta_secret.empty()) {
        if (const char* env = std::getenv("TETRIS_RELAY_SECRET")) meta_secret = env;
    }

    std::signal(SIGINT,  relay::on_signal);
    std::signal(SIGTERM, relay::on_signal);
#if defined(_WIN32)
    std::signal(SIGBREAK, relay::on_signal);
#endif

    if (!net::net_init()) {
        RLOG_ERROR("[relay] net_init 실패");
        return 1;
    }

    // Declared before every network owner: cleanup runs after their destruction,
    // including setup failures and loops that exit through an exception.
    struct NetworkLifetime {
        ~NetworkLifetime() { net::net_shutdown(); }
    } network_lifetime;

    try {

        std::unique_ptr<meta::client::MetaClient> meta;
        std::string note = "meta=none (unranked mode)";
        if (!meta_url.empty()) {
            // secret 없이 ranked 로 뜨면 meta 가 POST /v1/matches 를 거절하므로 경기
            // 결과를 하나도 저장하지 못한다. 그 상태로 조용히 도는 대신 기동을 거부한다.
            if (meta_secret.empty()) {
                RLOG_ERROR("[relay] refusing to start: --meta set but no relay secret. "
                           << "Set --meta-secret or TETRIS_RELAY_SECRET (meta rejects "
                           << "POST /v1/matches without it).");
                return 2;
            }
            meta = std::make_unique<meta::client::MetaClient>(meta_url, meta_secret);
            if (!meta->valid()) {
                RLOG_ERROR("[relay] invalid --meta URL: " << meta_url);
                return 2;
            }
            note = "meta=" + meta_url;
        }

        // 앞단 루프 하나 + 포워딩 샤드 (loops-1)개 — 포워딩의 실효 병렬도가 loops-1
        // 인 이유가 이것이다. --loops 1 이면 단일 루프 모드로 앞단이 포워딩까지 직접
        // 한다 — 이 저장소 규모에서는 그쪽이 기본이다.
        relay::RelayLoop front(meta.get(), note);
        if (!front.init(port)) {
            return 1;
        }
        RLOG_INFO("[relay] per-IP limits: handshakes=" << relay::kMaxHandshakesPerIp
                  << " sessions=" << relay::IpAdmission::session_limit());

        if (loops > 1 && !front.can_shard()) {
            // 소켓을 다른 완료 포트로 옮길 수 없는 백엔드(IOCP)에서는 인계가 성립하지
            // 않는다. 조용히 반쯤 도는 대신 이유를 밝히고 단일 루프로 물러선다.
            RLOG_INFO("[relay] 이 플랫폼의 reactor 백엔드는 루프 간 소켓 이동을 "
                      "지원하지 않아 단일 루프로 실행합니다");
            loops = 1;
        }

        std::vector<std::unique_ptr<relay::RelayLoop>> shards;
        std::vector<relay::RelayLoop*>                 shard_ptrs;
        for (int i = 1; i < loops; ++i) {
            auto s = std::make_unique<relay::RelayLoop>(meta.get(), note);
            if (!s->init_shard((size_t)i)) {
                return 1;
            }
            shard_ptrs.push_back(s.get());
            shards.push_back(std::move(s));
        }
        front.set_shards(shard_ptrs);
        if (!shard_ptrs.empty()) {
            RLOG_INFO("[relay] forwarding shards: " << shard_ptrs.size());
        }

        std::vector<std::thread> threads;
        threads.reserve(shard_ptrs.size()); // Allocation failure precedes any run thread.
        std::atomic<bool> failed{false};
        try {
            for (auto* s : shard_ptrs) threads.emplace_back([s, &failed] {
                try { s->run(); }
                catch (...) {
                    failed.store(true);
                    relay::g_running.store(false);
                    // Fixed, allocation-free diagnostics; exception text may contain
                    // request data and another allocation failure must not skip join.
                    std::fputs("[relay] shard loop failed; stopping all loops\n", stderr);
                }
            });
            front.run(); // 앞단은 이 스레드에서 돈다
        } catch (...) {
            failed.store(true);
            relay::g_running.store(false);
            std::fputs("[relay] loop startup or front loop failed; stopping all loops\n", stderr);
        }
        relay::g_running.store(false);
        for (auto& th : threads) if (th.joinable()) th.join();
        return failed.load() ? 1 : 0;
    } catch (...) {
        relay::g_running.store(false);
        std::fputs("[relay] loop setup failed\n", stderr);
        return 1;
    }
}
