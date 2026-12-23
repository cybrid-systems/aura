#include "core/scale_constants.hh"
// ──────────────────────────────────────────────────────────────
//  transport.hh — local bus control plane (#5123)
//
//  A Unix socket carries fixed-size control frames; the image travels
//  once over SCM_RIGHTS. Frames carry offsets and lengths, never CCT or
//  patch payloads. The image is sealed shrink/grow, and a peer checks
//  the seals before mapping.
// ──────────────────────────────────────────────────────────────
#ifndef AURA_BUS_TRANSPORT_HH
#define AURA_BUS_TRANSPORT_HH

#include "bus/approval.hh"
#include "bus/budget.hh"
#include "bus/capability.hh"
#include "bus/channel.hh"
#include "bus/constraint.hh"
#include "bus/contract.hh"
#include "bus/degrade.hh"
#include "bus/gate.hh"
#include "bus/image.hh"
#include "bus/replay.hh"
#include "bus/round.hh"
#include "bus/slo.hh"
#include "bus/supervisor.hh"
#include "bus/tasks.hh"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace aura::bus {

inline constexpr std::uint32_t kBusAbiMajor = 1;
inline constexpr std::uint32_t kBusAbiMinor = 1;
inline constexpr std::size_t kBusDefaultImageBytes = 256u << 20;
inline constexpr std::size_t kBusMaxControlFrame = 4096;
inline constexpr std::uint32_t kBusMaxLoans = 8;

enum class FrameType : std::uint16_t {
    Hello = 1,
    HelloOk = 2,
    HelloReject = 3,
    Subscribe = 4,
    Unsubscribe = 5,
    Reserve = 6,
    Publish = 7,
    Credit = 8,
    CatchUp = 9,
    Grant = 10,
    Revoke = 11,
    Trial = 12,
    Keep = 13,
    Rollback = 14,
    Query = 15,
    AuditQuery = ::aura::scale::kBits16,
    Error = ::aura::scale::kSeventeen,
    Disconnect = ::aura::scale::kEighteen,
    ConstraintRollback = 19,
    ConstraintInstall = ::aura::scale::kTwenty,
    // #5379: bind the five-tuple evidence to a trial before KEEP.
    EvidenceBind = ::aura::scale::kTwentyOne,
    // #5381: seal an active Canary worldline after its window.
    CanaryConfirm = ::aura::scale::kTwentyTwo,
    // #5378: append a candidate define source to the string table.
    SourcePublish = ::aura::scale::kTwentyThree,
    // #5379: query the coordinator's digest of a trial's patch bytes.
    CandidateDigest = ::aura::scale::kTwentyFour,
    // #5377: a session presents a granted token to narrow its own caps
    // to the token's effective (scoped) capability — the judge activates
    // the host's delegated keep+rollback on a single worldline.
    GrantActivate = ::aura::scale::kTwentyFive,
    // #5391: bind the judge's held-out evidence to a trial; the
    // coordinator recomputes the admission verdict from it.
    GateBind = 26,
    // #5392: replay the audit log — reconstruct the worldline
    // lineage, check its integrity and reproduce the verdicts.
    AuditReplay = ::aura::scale::kTwentySeven,
    // #5393: ask the coordinator to open an admission round, and
    // query the round state and its budget.
    RoundOpen = ::aura::scale::kTwentyEight,
    RoundQuery = 29,
    // #5394: the degradation detector — read its state, install a new
    // configuration or roll the previous one back.
    DegradeQuery = ::aura::scale::kThirty,
    DegradeConfig = ::aura::scale::kThirtyOne,
    // #5395: the bus's own performance counters and capacity plan.
    SloQuery = ::aura::scale::kBits32,
    // #5397: the host's live define names, so a peer can address a
    // function by name (the node ids are host-local).
    DefineQuery = ::aura::scale::kThirtyThree,
    // #5397: the reproduction package of one worldline — the evidence
    // five-tuple, the held-out windows, the policy snapshot and the
    // verdict. A KEEP re-run from the package must reach the same verdict.
    ReproQuery = 34,
    // #5397: read back a committed string-table entry (a candidate
    // define's source). The judge measures the candidate body, so it
    // must see the text the proposer committed.
    SourceRead = 35,
    // #5399: one task-board verb (post/claim/heartbeat/complete/fail/
    // status). The op travels in the body so the frame namespace grows
    // by one, not by six.
    TaskAction = ::aura::scale::kThirtySix,
    TaskReply = 37,
    // #5404: request/approve/deny an object (a task/contract id).
    ApprovalAction = 38,
    ApprovalReply = 39,
    // #5402: create/query a contract and record its terminal evidence.
    ContractAction = ::aura::scale::kForty,
    ContractReply = 41,
    // #5403: task/global budget charge and report.
    BudgetAction = 42,
    BudgetReply = 43,
    // #5400: the supervisor's scaling query. The host measures its
    // own CPU/memory slack and replies with the worker count it fits.
    SupervisorQuery = 44,
    // #5422: the supervisor's spawn accounting. A note is write-only:
    // the host audits the workers the supervisor started/stopped and
    // the live count after the change.
    SupervisorNote = 45,
};

enum class RejectReason : std::uint16_t {
    None = 0,
    Version = 1,
    Schema = 2,
    Seals = 3,
    Permission = 4,
    Workspace = 5,
    ImageSize = 6,
    Protocol = 7,
};

struct FrameHeader {
    std::uint32_t len = 0; // body bytes after this header
    std::uint16_t type = 0;
    std::uint16_t flags = 0;
    std::uint64_t session = 0;
};

struct HelloBody {
    std::uint16_t abi_major = 0;
    std::uint16_t abi_minor = 0;
    std::uint8_t schema_id[16] = {};
    std::uint64_t layout_version = 0;
    std::uint32_t pid = 0;
    std::uint32_t role = 0;
    std::uint64_t caps = 0;
    std::uint64_t channels = 0;
    std::uint64_t max_loans = 0;
    std::uint64_t workspace_id = 0;
    std::uint32_t image_bytes = 0;
    std::uint32_t reserved = 0;
};

struct HelloOkBody {
    std::uint64_t session = 0;
    std::uint64_t caps = 0;
    std::uint64_t image_size = 0;
    std::uint8_t schema_id[16] = {};
    std::uint64_t committed_bytes = 0;
    std::uint64_t channels = 0;
    std::uint64_t max_loans = 0;
};

struct ErrorBody {
    std::uint32_t code = 0;
    std::uint32_t reserved = 0;
    char message[56] = {};
};

struct HelloRejectBody {
    std::uint16_t reason = 0;
    std::uint16_t reserved = 0;
    char detail[60] = {};
};

// Reserve / Publish / Credit body: channel, image offset and length,
// generation and worldline. No payload bytes.
struct GrantBody {
    std::uint64_t parent = 0; // 0 = derive from this session's root grant
    Capability caps{};
};

// Subscribe / CatchUp / Publish reply. `count` is the number of records
// in THIS reply's range (offset..offset+length); `total` is the channel's
// committed record count — the cursor a reader passes back as since-count.
// Added in ABI minor 1 (#5385): before, count carried the total and an
// incremental range decoded to zero rows.
struct ChannelBody {
    std::uint64_t channel = 0;
    std::uint64_t generation = 0;
    std::uint64_t count = 0;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::uint64_t snapshot = 0;
    std::uint64_t total = 0;
};

struct CatchUpBody {
    std::uint64_t channel = 0;
    std::uint64_t generation = 0; // last observed generation
    std::uint64_t count = 0;      // last observed record count
    std::uint64_t reserved = 0;
};

struct AuditQueryBody {
    std::uint64_t worldline = 0; // 0 = all events
    std::uint64_t actor = 0;     // 0 = all tokens
    std::uint64_t since_seq = 0; // 1-based event sequence; 0 = from the start
    std::uint64_t reserved = 0;
};

struct AuditWire {
    std::uint64_t kind = 0;
    std::uint64_t token = 0;
    std::uint64_t worldline = 0;
    std::uint64_t result = 0;
    std::uint64_t version = 0;
    std::uint64_t timestamp_ms = 0;
    std::uint64_t seq = 0; // 1-based position in the coordinator log
    char reason[64] = {};
};

struct AuditReply {
    std::uint64_t count = 0;
    std::uint64_t truncated = 0;
};

// #5392: the audit replay request. The replay always covers the whole
// control-plane log; the fields are reserved for a narrower view.
struct AuditReplayBody {
    std::uint64_t worldline = 0;
    std::uint64_t since_seq = 0;
    std::uint64_t flags = 0;
};

// The audit replay reply: the report, then one row per worldline.
struct AuditReplayReply {
    std::uint64_t events = 0;
    std::uint64_t worldlines = 0;
    std::uint64_t keeps = 0;
    std::uint64_t findings = 0;
    std::uint64_t first_seq = 0;
    std::uint64_t first_kind = 0;
    std::uint64_t truncated = 0;
    std::uint64_t run = 0; // the workspace the log belongs to
    char first_reason[48] = {};
};

// One worldline of the reconstructed lineage.
struct AuditReplayNode {
    std::uint64_t worldline = 0;
    std::uint64_t parent = 0;
    std::uint64_t state = 0;
    std::uint64_t trial_seq = 0;
    std::uint64_t keep_seq = 0;
    std::uint64_t verdict_seq = 0;
    std::uint64_t constraint = 0;
    std::uint64_t reproduced = 0;
    std::uint64_t fingerprint = 0;
    std::uint64_t timestamp_ms = 0;
    std::uint64_t baseline_gen = 0;
    std::uint64_t candidate_hash = 0;
    std::uint64_t workload_sym = 0;
    std::uint64_t seed = 0;
    std::uint64_t verifier_version = 0;
    std::uint64_t gate_verdict = 0;
    std::uint64_t gate_family = 0;
    std::int64_t adjusted_ppm = 0;
    char reason[48] = {};
};

struct GrantReply {
    std::uint64_t token = 0;
};

// #5397: the host's live define names. The node ids belong to the
// host's own workspace AST, so a peer that wants to rewrite a named
// function asks the host instead of guessing.
struct DefineReply {
    std::uint64_t count = 0;
    std::uint64_t truncated = 0;
};

struct DefineWire {
    char name[64] = {};
    std::uint64_t node = 0;
};

// #5393: the round request and the round reply. The reply carries
// both the state and the budget, so one struct answers both queries.
struct RoundRequestBody {
    std::uint64_t kind = 0; // 0 = state, 1 = budget
    std::uint64_t reserved = 0;
    std::uint64_t reserved2 = 0;
};

struct RoundReplyBody {
    std::uint64_t phase = 0; // the RoundPhase
    std::uint64_t round_id = 0;
    std::uint64_t worldline = 0;
    std::uint64_t opened = 0;  // the rounds opened so far
    std::uint64_t sealed = 0;  // the rounds sealed so far
    std::uint64_t wall_ms = 0; // the per-round wall budget
    std::uint64_t cooldown_ms = 0;
    std::uint64_t max_rounds = 0;
    std::uint64_t version = 0;
    char reason[48] = {};
};

// #5394: the degradation detector. The query reads its state; the
// config frame installs a new configuration (kind 0) or rolls the
// previous one back (kind 1). The keys follow the fixed prefix: one
// (key, direction) pair per watched metric.
struct DegradeQueryBody {
    std::uint64_t kind = 0; // 0 = the state, 1 = the config
    std::uint64_t reserved = 0;
    std::uint64_t reserved2 = 0;
};

struct DegradeConfigBody {
    std::uint64_t min_samples = 0;
    std::uint64_t ewma_alpha_ppm = 0;
    std::uint64_t drift_ppm = 0;
    std::uint64_t limit_ppm = 0;
    std::uint64_t calm_samples = 0;
    std::uint64_t key_count = 0;
    std::uint64_t flags = 0; // bit 0 = roll back instead of installing
};

struct DegradeKeyBody {
    std::uint64_t key = 0;
    std::uint64_t higher_is_worse = 0;
};

struct DegradeReplyBody {
    std::uint64_t version = 0;
    std::uint64_t samples = 0;
    std::uint64_t alerts = 0;
    std::uint64_t last_change = 0;
    std::uint64_t key_count = 0;
    std::uint64_t min_samples = 0;
    std::uint64_t ewma_alpha_ppm = 0;
    std::uint64_t drift_ppm = 0;
    std::uint64_t limit_ppm = 0;
    std::uint64_t calm_samples = 0;
    char reason[32] = {};
};

// #5395: the performance counters and the capacity plan. One reply
// carries both; the request says which one the peer wants.
struct SloQueryBody {
    std::uint64_t kind = 0; // 0 = the counters, 1 = the capacity plan
    std::uint64_t reserved = 0;
    std::uint64_t reserved2 = 0;
};

struct SloReplyBody {
    std::uint64_t frames = 0;
    std::uint64_t frame_cpu_ns = 0;
    std::uint64_t p99_cpu_ns = 0;
    std::uint64_t publishes = 0;
    std::uint64_t publish_cpu_ns = 0;
    std::uint64_t attaches = 0;
    std::uint64_t attach_cpu_ns = 0;
    std::uint64_t catchups = 0;
    std::uint64_t catchup_max = 0;
    std::uint64_t rounds = 0;
    std::uint64_t low = 0;
    std::uint64_t remaining[5] = {};
    std::uint64_t committed_bytes = 0;
    std::uint64_t image_bytes = 0;
    // #5428: the string-table room (source-carrier slots and bytes).
    std::uint64_t source_slots = 0;
    std::uint64_t source_bytes = 0;
    std::uint64_t loans = 0;   // the loans the peers hold
    std::uint64_t pending = 0; // the trials that are still pending
};

// #5400: the supervisor plan. A read-only query: the caller asks,
// the host measures and audits the decision.
struct SupervisorQueryBody {
    std::uint64_t reserved = 0;
};

struct SupervisorReplyBody {
    std::uint64_t workers = 0;      // the workers the slack holds now
    std::uint64_t cpu_free_pct = 0; // idle share of the machine (0-100)
    std::uint64_t mem_free_mb = 0;  // MemAvailable at decision time
    std::uint64_t reason = 3;       // 0 ok, 1 CPU, 2 memory, 3 insufficient
    // #5422: the board's open tasks. A supervisor starts workers only
    // for work; capacity alone must not spawn an idle loop.
    std::uint64_t open_tasks = 0;
};

// #5422: the supervisor's spawn accounting. spawned/stopped are the
// changes this cycle; alive is the live child count after them.
struct SupervisorNoteBody {
    std::uint64_t spawned = 0;
    std::uint64_t stopped = 0;
    std::uint64_t alive = 0;
    std::uint64_t reserved = 0;
};

struct DegradeKeyStateBody {
    std::uint64_t key = 0;
    std::uint64_t higher_is_worse = 0;
    std::uint64_t samples = 0;
    std::uint64_t alerts = 0;
    std::int64_t ewma = 0;
    std::int64_t cusum_ppm = 0;
};

struct LoanBody {
    std::uint64_t channel = 0;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::uint64_t generation = 0;
    std::uint64_t worldline = 0;
};

// #5379: candidate evidence five-tuple. Bound to a trial with
// EvidenceBind; KEEP re-checks baseline/candidate against the live
// workspace and the committed patch bytes. Zero fields are "absent".
struct EvidenceBody {
    std::uint64_t worldline = 0;
    std::uint64_t baseline_gen = 0;
    std::uint64_t candidate_hash = 0;
    std::uint64_t workload_sym = 0;
    std::uint64_t seed = 0;
    std::uint64_t verifier_version = 0;
};

// #5399: the task-board request. op selects the verb; task_id 0 on a
// claim means "the oldest open task". lease_ms 0 uses the coordinator
// default. ref is an opaque contract/worldline/result value.
struct TaskRequestBody {
    std::uint64_t op = 0; // 0 post, 1 claim, 2 heartbeat, 3 complete, 4 fail, 5 status
    std::uint64_t task_id = 0;
    std::uint64_t parent = 0;
    std::uint64_t lease_ms = 0;
    std::uint64_t ref = 0;
    std::uint64_t flags = 0;
    std::uint64_t reserved = 0;
};

// #5399: the task reply. state is a TaskState; owner is the holder's
// root token; count is the number of open tasks for a status query.
struct TaskReplyBody {
    std::uint64_t task_id = 0;
    std::uint64_t state = 0;
    std::uint64_t owner = 0;
    std::uint64_t lease_epoch = 0;
    std::uint64_t deadline_ms = 0;
    std::uint64_t parent = 0;
    std::uint64_t ref = 0;
    std::uint64_t count = 0;
    char reason[32] = {};
};

// #5404: decision 0 requests a pending approval (timeout default 5 min),
// 1 approves, 2 denies. object is a task id (or a contract fingerprint).
struct ApprovalRequestBody {
    std::uint64_t object = 0;
    std::uint64_t decision = 0;
    std::uint64_t timeout_ms = 0;
    std::uint64_t reserved = 0;
};

struct ApprovalReplyBody {
    std::uint64_t object = 0;
    std::uint64_t state = 0; // ApprovalState
    std::uint64_t deadline_ms = 0;
    std::uint64_t actor = 0;
    char reason[32] = {};
};

// #5402: op 0 create, 1 status, 2 evidence.
struct ContractRequestBody {
    std::uint64_t op = 0;
    std::uint64_t task = 0;
    std::uint64_t test_ref = 0;
    std::uint64_t metric_floor = 0;
    std::uint64_t tests_passed = 0;
    std::uint64_t metric = 0;
    std::uint64_t reserved = 0;
};

struct ContractReplyBody {
    std::uint64_t task = 0;
    std::uint64_t fingerprint = 0;
    std::uint64_t state = 0; // ApprovalState
    std::uint64_t test_ref = 0;
    std::uint64_t metric_floor = 0;
    std::uint64_t tests_passed = 0;
    std::uint64_t metric = 0;
    std::uint64_t has_evidence = 0;
    char reason[32] = {};
};

// #5403: op 0 report (task 0 = global), 1 charge.
struct BudgetRequestBody {
    std::uint64_t op = 0;
    std::uint64_t task = 0;
    std::uint64_t tokens = 0;
    std::uint64_t wall_ms = 0;
    std::uint64_t failures = 0;
    std::uint64_t reserved = 0;
};

struct BudgetReplyBody {
    std::uint64_t task = 0;
    std::uint64_t tokens = 0;
    std::uint64_t token_limit = 0;
    std::uint64_t wall_ms = 0;
    std::uint64_t wall_limit_ms = 0;
    std::uint64_t failures = 0;
    std::uint64_t failure_limit = 0;
    std::uint64_t flags = 0; // bit 0 tripped, bit 1 global tripped
    char reason[48] = {};
};

// #5397: the reproduction package of one worldline. It carries
// everything the admission decision was made from, so the decision can
// be re-run offline and must land on the same verdict.
struct ReproPackage {
    EvidenceBody five{};         // the evidence five-tuple (#5379)
    GateEvidenceBody gate{};     // the held-out windows (#5391)
    GateVerdictRecord verdict{}; // the coordinator's own verdict
    GatePolicy policy{};         // the policy snapshot that decided it
    std::uint64_t has_five = 0;
    std::uint64_t has_gate = 0;
    std::uint64_t has_verdict = 0;
};


// ConstraintInstall body prefix: name/source bytes follow the two lengths.
struct ConstraintWire {
    std::uint32_t name_len = 0;
    std::uint32_t source_len = 0;
};

static_assert(sizeof(FrameHeader) == ::aura::scale::kBits16);
static_assert(sizeof(HelloBody) == ::aura::scale::kEighty);
static_assert(sizeof(HelloOkBody) == ::aura::scale::kBits64);
static_assert(sizeof(ErrorBody) == ::aura::scale::kBits64);
static_assert(sizeof(HelloRejectBody) == ::aura::scale::kBits64);
static_assert(sizeof(AuditQueryBody) == ::aura::scale::kBits32);
static_assert(sizeof(AuditWire) == 120);
static_assert(sizeof(AuditReply) == ::aura::scale::kBits16);
static_assert(sizeof(AuditReplayBody) == ::aura::scale::kTwentyFour);
static_assert(sizeof(AuditReplayReply) == 112);
static_assert(sizeof(AuditReplayNode) == 192);
static_assert(sizeof(ChannelBody) == ::aura::scale::kFiftySix);
static_assert(sizeof(CatchUpBody) == ::aura::scale::kBits32);
static_assert(sizeof(GrantBody) == ::aura::scale::kBits64);
static_assert(sizeof(GrantReply) == 8);
static_assert(sizeof(RoundRequestBody) == ::aura::scale::kTwentyFour);
static_assert(sizeof(RoundReplyBody) == 120);
static_assert(sizeof(DegradeQueryBody) == ::aura::scale::kTwentyFour);
static_assert(sizeof(DegradeConfigBody) == ::aura::scale::kFiftySix);
static_assert(sizeof(DegradeKeyBody) == ::aura::scale::kBits16);
static_assert(sizeof(DegradeReplyBody) == 112);
static_assert(sizeof(DegradeKeyStateBody) == ::aura::scale::kFortyEight);
static_assert(sizeof(LoanBody) == ::aura::scale::kForty);
static_assert(sizeof(EvidenceBody) == ::aura::scale::kFortyEight);
static_assert(sizeof(TaskRequestBody) == ::aura::scale::kFiftySix);
static_assert(sizeof(TaskReplyBody) == 96);
static_assert(sizeof(ApprovalRequestBody) == ::aura::scale::kBits32);
static_assert(sizeof(ApprovalReplyBody) == ::aura::scale::kBits64);
static_assert(sizeof(ContractRequestBody) == ::aura::scale::kFiftySix);
static_assert(sizeof(ContractReplyBody) == 96);
static_assert(sizeof(BudgetRequestBody) == ::aura::scale::kFortyEight);
static_assert(sizeof(BudgetReplyBody) == 112);

struct TransportError {
    int code = 0; // errno or RejectReason
    std::string message;
};

// Default socket path: $XDG_RUNTIME_DIR/aura/bus/<workspace-id>.sock.
std::string default_socket_path(std::uint64_t workspace_id);

// memfd_create(MFD_ALLOW_SEALING | MFD_CLOEXEC) + ftruncate + shrink/grow seals.
// Returns -1 on error.
int create_sealed_image(std::size_t bytes, TransportError* error);

// F_GET_SEALS must include SHRINK and GROW.
bool has_required_seals(int fd);

struct Attach {
    int sock = -1;
    int event = -1;
    int image_fd = -1;
    void* base = nullptr;
    std::size_t size = 0;
    std::uint64_t session = 0;
    std::uint64_t caps = 0;

    Attach() = default;
    Attach(const Attach&) = delete;
    Attach& operator=(const Attach&) = delete;
    Attach(Attach&& other) noexcept;
    Attach& operator=(Attach&& other) noexcept;
    ~Attach();

    [[nodiscard]] std::span<const std::byte> view() const {
        return {static_cast<const std::byte*>(base), size};
    }
    void close_all();
};

// Loan accounting per session. reserve() fails at the cap; reclaim()
// returns every outstanding loan on disconnect.
class LoanLedger {
public:
    LoanLedger(std::uint32_t cap = kBusMaxLoans)
        : cap_(cap) {}
    bool reserve();
    void release();
    std::uint64_t reclaim();
    void set_cap(std::uint32_t cap) { cap_ = cap; }
    [[nodiscard]] std::uint32_t outstanding() const { return outstanding_; }
    [[nodiscard]] std::uint64_t reclaimed_total() const { return reclaimed_; }

private:
    std::uint32_t cap_ = kBusMaxLoans;
    std::uint32_t outstanding_ = 0;
    std::uint64_t reclaimed_ = 0;
};

// #5377: one attached peer's state (socket, identity, loans, staging,
// subscriptions, partial-frame buffer). Defined after LoanLedger.
struct PeerSession {
    int conn_fd = -1;
    // The coordinator's reference to the peer's doorbell eventfd. The
    // peer got its own dup at handshake; a commit rings every OTHER
    // session's bell so judges and observers need no polling (#5377).
    int event_fd = -1;
    std::uint64_t session = 0;
    std::uint64_t root_token = 0;
    Capability caps{};
    LoanLedger loans{};
    std::array<LoanLedger, 7> channel_loans{};
    std::uint64_t staging_capacity = 0;
    std::uint64_t staging_used = 0;
    std::uint64_t subscribed = 0; // channel-id bitmask from Subscribe frames
    // Partial-frame accumulation: poll reports readability, never a
    // whole frame. The coordinator drains the socket without blocking.
    std::vector<std::byte> inbuf;
    // Handshake progress: the Hello may arrive in several reads; any
    // ancillary fds before the Hello are unexpected and closed.
    bool hello_done = false;
    std::vector<std::byte> hello_buf;
    // #5396: the frame rate bucket. The tokens are scaled by 1000 so
    // the refill stays exact; the session starts with a full bucket.
    std::uint64_t frame_tokens = 0;
    std::uint64_t frame_refill_ms = 0;
    // #5396: the handshake deadline. A connection that never says
    // hello must not hold a session slot forever.
    std::uint64_t hello_deadline_ms = 0;
};

bool send_frame(int fd, FrameType type, std::uint64_t session, std::span<const std::byte> body);
bool recv_frame(int fd, FrameHeader* header, std::span<std::byte> body, TransportError* error);

// A session's reply buffer. One recvmsg takes a reply's header and as
// much of its body as is queued; what the read overtakes of the next
// frame waits here, so a reply costs one syscall instead of a header
// read and a body read.
struct FrameBuffer {
    std::vector<std::byte> bytes;
    std::size_t len = 0; // the bytes at the head of `bytes` not handed out yet
};

// recv_frame over a session buffer: the surplus of a read stays buffered
// for the next call, and a frame that arrives in pieces is assembled.
bool recv_frame_buffered(int fd, FrameBuffer& buffer, FrameHeader* header,
                         std::span<std::byte> body, TransportError* error);

// Coordinator side: listen, accept peers, handshake, hand out the
// sealed image, and serve every attached session until stop (#5377).
// #5396: the quotas a session must respect. The defaults are
// generous — a well-behaved peer never reaches them — but a flood, a
// stalled handshake or a constraint-write loop is cut off.
struct PeerQuota {
    // The control frames a session may send per second, sustained. The
    // bucket below lets a legitimate bulk publish through; a peer that
    // wants more than the sustained rate drains the bucket and is cut
    // off.
    std::uint64_t frame_rate = ::aura::scale::kThousand;
    // The bucket depth: the frames a session may send back to back.
    // When `frame_burst_explicit` is false the server derives the depth
    // from the delivered image (at least 20000, #5426); when true the
    // value above is used verbatim (#5469) — including 20000.
    std::uint64_t frame_burst = 20000;
    bool frame_burst_explicit = false;
    // The handshake deadline.
    std::uint64_t hello_timeout_ms = ::aura::scale::kTenThousand;
    // The constraint changes a session may make per window.
    std::uint64_t constraint_changes_per_window = ::aura::scale::kBits16;
    std::uint64_t constraint_window_ms = ::aura::scale::kThousand;
};

class Server {
public:
    Server() = default;
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    ~Server();

    bool listen_at(const std::string& path, std::size_t image_bytes, std::uint64_t workspace_id,
                   TransportError* error);
    // Workspace allow policy and sandbox preset applied at attach. With
    // no policy every role is denied.
    void set_policy(const WorkspacePolicy& policy, SandboxPreset preset = SandboxPreset::Dev) {
        constraints_.set_initial_policy(policy);
        preset_ = preset;
    }
    // build() fills the mapped image before sealing. It must leave a
    // valid header/committed prefix at the committed bytes it reports.
    using BuildFn = std::function<bool(std::span<std::byte>, std::string*)>;
    bool accept_one(const BuildFn& build, Attach* out, TransportError* error);

    // Read until EOF. Control frames are consumed; Reserve consumes a
    // loan, Credit releases one. Returns true when the peer disconnected.
    bool wait_disconnect(TransportError* error);

    // #5377: serve every attached peer concurrently from one coordinator
    // thread (poll over the listener, the wake eventfd and all session
    // sockets). A peer crash/EOF rolls back only that session's pending
    // trials and reclaims only its loans. Returns when stop() is called
    // or the listener dies. The single-peer accept_one/wait_disconnect
    // pair stays for the #5123 harnesses; serve() is the host path.
    void serve(const BuildFn& build);
    // A session whose coordinator this process hosts can hand a frame
    // over on its own thread instead of the socket round trip: the
    // frame runs under the turn lock, between two coordinator turns,
    // and what it writes as a reply is handed back in `reply`. False,
    // with nothing done, when the frame has to take the socket: the
    // type reaches back into the host (a KEEP of a trial that carries
    // source, the define list, a session end) or an observation is
    // running (a published metric can revert it). Only a session
    // attached through serve() is found.
    bool serve_in_process(std::uint64_t session, FrameType type, std::span<const std::byte> body,
                          std::vector<std::byte>* reply);

    // Issue #5128: unblock accept_one / wait_disconnect / serve so a host
    // thread can stop. Shutdown only; the serving thread still closes fds.
    void stop();

    // #5378: the host's live-workspace apply callback. Runs on the
    // coordinator thread AFTER the constraint gate passes and BEFORE the
    // worldline is marked Kept. `patches` are the trial's committed patch
    // records; `sources[i]` is the string-table text for a source-carrier
    // patch (empty for immediate field patches); `generation` is the
    // workspace generation the trial opened at. Return false (with *why)
    // to reject the KEEP; the callback must leave the live workspace
    // byte-identical on failure.
    using ApplyFn = std::function<bool(
        std::uint64_t worldline, std::uint64_t generation, std::span<const PatchRecord> patches,
        std::span<const std::string> sources, bool canary, std::string* why)>;
    void set_apply_callback(ApplyFn fn) { apply_ = std::move(fn); }
    // #5397: the host's live define names and their node ids. The
    // coordinator asks on a DefineQuery frame; the host answers from
    // its own workspace AST (the node ids are host-local).
    using DefineNodesFn =
        std::function<bool(std::vector<std::pair<std::string, std::uint64_t>>* out)>;
    void set_define_nodes_callback(DefineNodesFn fn) { define_nodes_ = std::move(fn); }
    // #5381: restore the live workspace to the pre-canary snapshot.
    // Runs on the coordinator thread when an observation reverts.
    using RevertFn = std::function<bool(std::uint64_t worldline, std::string* why)>;
    void set_revert_callback(RevertFn fn) { revert_ = std::move(fn); }
    // The coordinator forgot the worldlines below `horizon` (their Trial
    // events left the audit window): the host drops what it kept for them.
    // Runs on the coordinator thread.
    using ForgetFn = std::function<void(std::uint64_t horizon)>;
    void set_forget_callback(ForgetFn fn) { forget_ = std::move(fn); }
    // The host advances this after each successful apply; trials record
    // it as their baseline and KEEP rejects a stale one (#5378/#5379).
    void set_workspace_generation(std::uint64_t gen) { workspace_gen_ = gen; }
    [[nodiscard]] std::uint64_t workspace_generation() const { return workspace_gen_; }

    // #5381: canary observation parameters (0 = window/floor disabled).
    void set_canary_window(std::uint64_t ticks) { canary_window_ = ticks; }
    void set_canary_floor(std::uint64_t floor) { canary_floor_ = floor; }
    void set_canary_metric_key(std::uint64_t key) { canary_metric_key_ = key; }
    // #5379: when set, every KEEP must carry a matching evidence
    // five-tuple (the v0.3.1 closed-loop gate). Off by default so the
    // v0.3.0 single-tool surface keeps working.
    void set_evidence_required(bool required) { evidence_required_ = required; }
    // #5391: the statistical admission policy. When required, every
    // KEEP must carry held-out evidence whose recomputed, family
    // corrected statistic clears the bar, and the round must carry a
    // negative control the statistics reject.
    void set_gate_policy(const GatePolicy& policy) {
        gate_policy_ = policy;
        negative_keeps_.configure(policy.budget_window);
    }
    [[nodiscard]] const GatePolicy& gate_policy() const { return gate_policy_; }
    // The evidence bound to a trial (nullptr when unbound).
    [[nodiscard]] const GateEvidenceBody* gate_evidence(std::uint64_t worldline) const;
    // The coordinator's admission verdict for a trial (nullptr when the
    // trial never reached the gate).
    [[nodiscard]] const GateVerdictRecord* gate_verdict(std::uint64_t worldline) const;
    // The negative-KEEP window: how many KEEPs turned out harmful.
    [[nodiscard]] const NegativeKeepWindow& negative_keeps() const { return negative_keeps_; }
    // #5392: replay the audit log — reconstruct the worldline
    // lineage, check its integrity and reproduce the admission
    // verdicts. A read: it changes nothing.
    [[nodiscard]] ReplayReport replay() const;
    // #5393: the admission round state machine. The host decides; the
    // peers propose and adjudicate.
    void set_round_budget(const RoundBudget& budget) { round_.configure(budget); }
    [[nodiscard]] const RoundMachine& round() const { return round_; }
    [[nodiscard]] const RoundCheckpoint& round_checkpoint() const { return round_checkpoint_; }
    // Open a round. Fails when one is active, when an observation is
    // unsealed, during the cooldown, or when the round cap is reached.
    bool round_open(std::uint64_t session, std::string* why);
    // The round's candidate was opened.
    void round_note_trial(std::uint64_t worldline, std::uint64_t owner_session);
    // A session activated a grant scoped to the round's candidate:
    // it is the round's judge.
    void round_note_judge(std::uint64_t session);
    // The candidate is being adjudicated.
    void round_note_keep(std::uint64_t worldline);
    // The candidate was kept (under observation or sealed).
    void round_note_seal(std::uint64_t worldline, bool canary);
    // The observation sealed.
    void round_note_canary_seal(std::uint64_t worldline);
    // Fail closed: the round is abandoned and its pending candidate
    // rolls back.
    void round_roll(std::string_view reason);
    // The budget: a round that ran out of wall clock is closed.
    void round_budget_check();
    // The checkpoint file (next to the socket).
    void set_round_checkpoint_path(const std::string& path) { round_checkpoint_path_ = path; }
    // Load the checkpoint and continue the round counter: a restarted
    // host resumes instead of repeating the sealed work.
    void round_resume();
    // #5399: the task board's checkpoint (next to the socket) and the
    // board itself. A restarted host resumes the open/claimed tasks.
    void set_task_checkpoint_path(const std::string& path) { task_checkpoint_path_ = path; }
    bool task_resume(std::string* why);
    [[nodiscard]] const TaskBoard& task_board() const { return tasks_; }
    // #5427: false when a restored task's gate state (contract/approval/
    // budget) could not be recovered; every completion/claim on a
    // restored task then fails closed.
    [[nodiscard]] bool gates_lost() const { return !lost_gates_.empty(); }
    // #5403: task/global budget limits. The defaults are bounded.
    void set_budget_policy(const BudgetPolicy& policy);
    [[nodiscard]] const BudgetLedger& budget() const { return budget_; }
    // #5395: the bus's own performance counters and capacity plan.
    [[nodiscard]] const SloCounters& slo() const { return slo_; }
    [[nodiscard]] CapacityPlan capacity_plan() const;
    // The performance counters or the capacity plan.
    bool slo_query(std::uint64_t kind, SloReplyBody* out, std::string* why);
    // #5400: measure the host's own slack and record the scaling
    // decision. No fixed worker cap: the machine's slack is the bound.
    bool supervisor_query(SupervisorReplyBody* out, std::string* why);
    // #5422: audit the supervisor's spawn/shrink accounting.
    void supervisor_note(const SupervisorNoteBody& note);
    // #5394: the degradation detector. The host watches the configured
    // metrics and opens a round when a degradation is sustained.
    void set_degrade_config(const DegradeConfig& config) { degrade_.configure(config); }
    // #5396: the adversarial peer quotas.
    void set_peer_quota(const PeerQuota& quota) {
        peer_quota_ = quota;
        frame_burst_cache_ = 0;
    }
    [[nodiscard]] const PeerQuota& peer_quota() const { return peer_quota_; }
    [[nodiscard]] const DegradeDetector& degrade() const { return degrade_; }
    // The detector fired: open a round (the signal state) or, while an
    // observation runs, roll that observation back.
    void degrade_alert(std::uint64_t key);

    // Loan ledgers of the most recent single-peer session (accept_one /
    // wait_disconnect). serve() keeps per-session ledgers in its table.
    [[nodiscard]] const LoanLedger& loans() const { return loans_; }
    // Per-channel loan ledgers: one channel cannot starve another (#5125).
    [[nodiscard]] const LoanLedger& channel_loans(Channel channel) const {
        return channel_loans_[static_cast<std::size_t>(channel)];
    }
    [[nodiscard]] const std::string& path() const { return path_; }
    [[nodiscard]] const AuditLog& audit() const { return audit_; }
    [[nodiscard]] const WorldlineLedger& worldlines() const { return worldlines_; }
    [[nodiscard]] Capability session_capability() const { return session_caps_; }
    // #5377: live session count on the serve() path (0 while idle).
    [[nodiscard]] std::size_t peer_count() const { return peers_.size(); }
    // Coordinator-side constraint installation (not a wire frame: the
    // constraint object is executable and stays local).
    bool install_constraints(ConstraintSet set, std::string* why);
    // EDSL source binding: register the compiled predicate for a rule name;
    // sessions may install that source under constraint-write. Unknown names
    // are rejected (never silently allow).
    void register_constraint_predicate(std::string name, ConstraintPredicate check);
    // Versioned policy change; requires constraint-write and audits a
    // ConstraintChange, never a plain keep.
    bool install_policy(const Capability& caps, WorkspacePolicy policy, std::string* why);
    [[nodiscard]] const ConstraintStore& constraints() const { return constraints_; }
    // #5379: the trial's bound evidence, if any (nullptr when unbound).
    [[nodiscard]] const EvidenceBody* evidence(std::uint64_t worldline) const;

private:
    // Shared handshake: validate Hello, resolve caps, build/reuse the
    // image, send HelloOk. out != nullptr fills a peer Attach (the
    // accept_one harness path); out == nullptr keeps the mapping on the
    // coordinator only (serve).
    bool handshake(int conn_fd, const HelloBody& hello, const BuildFn& build,
                   std::uint64_t* session_out, Capability* caps_out, std::uint64_t* root_out,
                   int* event_out, std::uint64_t* staging_capacity_out, Attach* out,
                   TransportError* error);
    // Mirror one audit event into the in-process log and the image audit
    // section (when the builder reserved one).
    void record_audit(AuditKind kind, std::uint64_t token, std::uint64_t worldline = 0,
                      std::uint64_t detail = 0);
    void mirror_audit(const AuditEvent& event);
    // Serialize the current constraint set into the image constraints
    // section (header + name/source blob). No-op without a mapping.
    void write_constraints_image();
    // #5377: one control frame from one session. Returns false when the
    // session must end (Disconnect frame); the caller reclaims.
    bool handle_frame(PeerSession& peer, const FrameHeader& header,
                      std::span<const std::byte> body);
    // The shared frame switch, parameterized by the session's state so
    // the single-peer harness path and serve() run the same protocol.
    bool dispatch_frame(int conn_fd, std::uint64_t session, std::uint64_t root_token,
                        Capability& caps, LoanLedger& loans,
                        std::array<LoanLedger, 7>& channel_loans, std::uint64_t staging_capacity,
                        std::uint64_t& staging_used, std::uint64_t* subscribed,
                        const FrameHeader& header, std::span<const std::byte> body);
    // #5395: dispatch one control frame and account its CPU cost. The
    // publish cost is the whole Publish frame that committed a record.
    bool serve_frame(int conn_fd, std::uint64_t session, std::uint64_t root_token, Capability& caps,
                     LoanLedger& loans, std::array<LoanLedger, 7>& channel_loans,
                     std::uint64_t staging_capacity, std::uint64_t& staging_used,
                     std::uint64_t* subscribed, const FrameHeader& header,
                     std::span<const std::byte> body);
    // The audit window slid: forget every settled worldline below its
    // oldest Trial event (a pending trial and the observed one stay).
    void prune_worldlines();
    // The worldline of the oldest Trial event the audit window still
    // holds: the lineage and the paging cursors do not reach past it.
    [[nodiscard]] std::uint64_t audit_floor() const;
    // Whether a KEEP frame would apply to the host's live workspace:
    // its trial carries a source-carrier patch.
    [[nodiscard]] bool keep_reaches_host(std::span<const std::byte> body) const;
    // End a session: roll back its pending trials, reclaim its loans,
    // audit Disconnect, close its fds. Never touches other sessions.
    void finish_session(PeerSession& peer);
    // Note a committed change; the subscribers' doorbells ring when the
    // poll turn ends, one write per subscribed peer per turn.
    void notify_peers(std::uint64_t except_session);
    void flush_doorbells();
    // Append one worldline ledger record into the worldlines channel.
    void project_worldline(std::uint64_t id, WorldlineState state, ConstraintResult cr);
    // #5399: append one task event into the tasks channel (best effort)
    // and expire leases whose deadline passed.
    void commit_task_event(const TaskRecord& event);
    void task_expire();
    // #5404: the approval board and its expiry sweep.
    void approval_expire();
    [[nodiscard]] const ApprovalBoard& approvals() const { return approvals_; }
    // #5460: drop the gate state of tasks the retention window pruned
    // and rewrite the gate ledger alongside a compacted task checkpoint.
    void reap_task_retention();
    void gate_compact();
    // Return every task a cleanly detaching session still holds.
    void task_release_owner(std::uint64_t owner);
    // Re-project a record without rewriting the state it carries.
    void project_worldline_preserving(std::uint64_t id);
    // #5379: digest of a trial's committed patch bytes (FNV-1a 64).
    std::uint64_t candidate_digest(std::uint64_t worldline) const;
    // #5393: the digest of the candidate's *content* — the patch
    // targets plus the source texts they carry. The patch bytes alone
    // name the string table index, which is not stable across hosts;
    // the content is. 0 when the trial carries no patch.
    std::uint64_t candidate_content_digest(std::uint64_t worldline) const;
    // #5378: collect the trial's committed patch records from the image.
    std::vector<PatchRecord> trial_patches(std::uint64_t worldline) const;
    // The committed record count of the patches channel (0 without an
    // image): the ledger stamps a trial's patch window with it.
    std::uint32_t patches_committed() const;
    // #5381: canary bookkeeping on the coordinator thread.
    void canary_on_keep(std::uint64_t worldline);
    void canary_seal(std::uint64_t worldline, std::uint64_t token);
    void canary_revert(std::uint64_t worldline, std::string_view reason);
    void canary_check_metric(std::uint64_t key, std::uint64_t value);
    // #5391: the statistical admission. `why` names the refusal.
    bool gate_check(std::uint64_t worldline, std::uint64_t token, std::string* why);
    // The family size of a round: the candidates bound to it so far.
    std::uint64_t gate_family_size(std::uint64_t round_id) const;
    // True when the round carries a negative control candidate.
    bool gate_round_has_control(std::uint64_t round_id) const;
    // A KEEP that was reverted (or a control the statistics wrongly
    // accepted) feeds the negative-KEEP budget.
    void note_negative_keep(std::uint64_t worldline);
    // A negative event without a KEEP (a control the statistics
    // wrongly accepted).
    void note_negative_event();
    // Tighten the admission when the negative-KEEP rate is over the
    // budget.
    void gate_tighten_if_needed();
    // Record the round a candidate belongs to; the family grows as
    // more candidates bind.
    void gate_bind_round(std::uint64_t round_id, std::uint64_t worldline);

    std::string path_;
    std::size_t image_bytes_ = kBusDefaultImageBytes;
    std::uint64_t workspace_id_ = 0;
    int listen_fd_ = -1;
    // #5422: the cross-process host lock and socket ownership. A crash
    // leaves a socket path behind; the next host must be able to take it
    // over without ever unlinking a live host's socket.
    int lock_fd_ = -1;
    bool owns_path_ = false;
    // Single-peer path (accept_one/wait_disconnect) state.
    int conn_fd_ = -1;
    std::uint64_t session_ = 0;
    LoanLedger loans_{};
    std::array<LoanLedger, 7> channel_loans_{};
    std::uint64_t staging_capacity_ = 0;
    std::uint64_t staging_used_ = 0;
    Capability session_caps_{};
    std::uint64_t root_token_ = 0;
    // serve() path: the session table and the wake eventfd stop() writes.
    std::vector<PeerSession> peers_;
    // Bumped when a session leaves the table outside the loop (an
    // in-process frame ended it): a poll set taken before then names
    // the peers by position and is not used.
    std::uint64_t peers_epoch_ = 0;
    // The doorbells owed for the commits of the current poll turn.
    bool doorbell_pending_ = false;
    std::uint64_t doorbell_only_ = 0; // the one session that committed; 0 = several
    // The wake bell and the stop flag it wakes the loop for. stop()
    // rings the bell from another thread while the loop may already be
    // leaving, so both are atomic and the bell closes with the server.
    std::atomic<int> wake_fd_{-1};
    // The turn lock: a coordinator turn and an in-process frame
    // (serve_in_process) never touch the bus state at the same time,
    // whichever thread each runs on. The loop holds it around
    // everything but the poll.
    std::mutex turn_mutex_;
    // The loop is blocked in a poll without a deadline: a frame that
    // starts a deadline has to ring the bell.
    bool idle_ = false;
    // #5394: only a stop() request stops the coordinator; the wake
    // bell is just a wakeup.
    std::atomic<bool> stop_requested_{false};
    SandboxPreset preset_ = SandboxPreset::Dev;
    CapabilityTable caps_table_{};
    AuditLog audit_{};
    std::uint64_t audit_seq_ = 0;
    WorldlineLedger worldlines_{};
    std::uint64_t generation_ = 2;
    ConstraintStore constraints_{};
    std::unordered_map<std::string, ConstraintPredicate> predicate_registry_;
    std::byte* image_base_ = nullptr;
    std::size_t image_size_ = 0;
    // The host's own reference to the shared image fd (#5128): peers get
    // dup'd copies; the mapping and the memfd outlive every session.
    int host_image_fd_ = -1;
    // Trial records already projected into the worldlines channel (#5128).
    std::uint64_t projected_trials_ = 0;
    // #5425: worldline id -> record index in the worldlines channel. The
    // gate verdict re-projection used to scan the whole section for every
    // bound candidate, which is O(n^2) over a long run.
    std::unordered_map<std::uint64_t, std::uint64_t> worldline_record_index_;
    // #5378: host live-workspace apply + generation.
    ApplyFn apply_;
    DefineNodesFn define_nodes_;
    std::uint64_t workspace_gen_ = 0;
    RevertFn revert_;
    ForgetFn forget_;
    // #5381: generation the active canary applied at (seal advances to it).
    std::uint64_t canary_applied_gen_ = 0;
    bool evidence_required_ = false;
    // #5379: per-trial evidence bindings.
    std::unordered_map<std::uint64_t, EvidenceBody> evidence_;
    // #5391: the statistical admission state.
    GatePolicy gate_policy_{};
    std::unordered_map<std::uint64_t, GateEvidenceBody> gate_evidence_;
    std::unordered_map<std::uint64_t, GateVerdictRecord> gate_verdicts_;
    // The candidates of each admission round: the family the
    // multiple-comparison correction applies to.
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> gate_rounds_;
    std::vector<std::uint64_t> gate_round_order_;
    // The negative-KEEP window and the slot each KEEP holds in it.
    NegativeKeepWindow negative_keeps_{};
    std::unordered_map<std::uint64_t, std::size_t> gate_keep_slots_;
    // The worldline state follows the audit window. When the window
    // drops events, every settled worldline below its oldest Trial event
    // is forgotten (ledger record, evidence, verdicts, channel index); a
    // pending or observed one stays wherever its id falls.
    std::uint64_t pruned_through_ = 0; // the audit drop count pruned for
    // #5393: the admission round state machine and its checkpoint.
    RoundMachine round_{};
    RoundCheckpoint round_checkpoint_{};
    std::string round_checkpoint_path_;
    // #5399: the task board and its checkpoint.
    TaskBoard tasks_{};
    // #5460: the last validated section prefix per kind, so a re-attach
    // hashes and walks only the bytes committed since then.
    ImageDigestCache image_digest_cache_{};
    // #5404: task/scoped-contract approvals.
    ApprovalBoard approvals_{};
    // #5402: executable acceptance contracts.
    ContractBoard contracts_{};
    // #5403: task/global budget ledger.
    BudgetLedger budget_{};
    std::string task_checkpoint_path_;
    // #5427: the contract/approval/budget ledger persists beside the
    // task checkpoint. One append-only record stream, replayed on start.
    std::FILE* gate_checkpoint_ = nullptr;
    std::string gate_checkpoint_path_;
    // #5440: the per-task fail-closed set. A Lost record names its task;
    // re-issuing its gates appends a Recovered record and erases the id.
    std::unordered_map<std::uint64_t, std::uint8_t> lost_gates_{};
    bool gates_resume(std::string* why);
    void gate_mark_lost_all();
    void gate_clear_lost(std::uint64_t task);
    // #5456: the claim gate, shared by the supervisor's open-task count so
    // a blocked task does not keep a worker-spawn target alive.
    [[nodiscard]] bool claim_refusal(const Task& candidate, std::string* refusal) const;
    [[nodiscard]] std::size_t claimable_open_count() const;
    bool gate_persist_contract(const Contract& contract);
    bool gate_persist_approval(const ApprovalRecord& record);
    bool gate_persist_budget(std::uint64_t task, const BudgetUsage& usage);
    // #5394: the degradation detector.
    DegradeDetector degrade_{};
    // #5396: the quotas a session must respect.
    PeerQuota peer_quota_{};
    // #5426: the computed burst bucket (0 = not computed yet).
    mutable std::uint64_t frame_burst_cache_ = 0;
    // #5396: the per-session constraint-change counters
    // (session id -> (window start, changes)).
    std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>>
        constraint_windows_{};
    // The constraint-change quota: false when the session exhausted it.
    bool allow_constraint_change(std::uint64_t session, std::uint64_t root_token);
    // #5396: the frame rate bucket: false when the session exhausted it.
    bool allow_frame(PeerSession& peer);
    // #5426: the burst bucket follows the delivered image's channels
    // unless the operator pinned an explicit quota.
    [[nodiscard]] std::uint64_t frame_burst_frames() const;
    // #5395: the performance counters and the capacity plan.
    SloCounters slo_{};
    SloHistogram slo_hist_{};
    // Set by the Publish frame that committed; read by serve_frame.
    bool publish_committed_ = false;
    // #5381: at most one active canary; its window/floor parameters.
    std::uint64_t canary_worldline_ = 0;
    std::uint64_t canary_window_ = 0;
    std::uint64_t canary_floor_ = 0;
    std::uint64_t canary_metric_key_ = 0;
    std::uint64_t canary_ticks_ = 0;
    std::uint64_t canary_below_ = 0;
};

// Peer side: connect and complete the handshake.
class Client {
public:
    bool connect_to(const std::string& path, std::uint64_t workspace_id, std::uint32_t role,
                    std::uint64_t caps, Attach* out, TransportError* error);
};

// ── In-process sessions ──────────────────────────────────────
// A session attached by the process that hosts its coordinator keeps
// its socket for the reply, but its requests do not travel it:
// send_request hands them to Server::serve_in_process on the caller's
// thread. The registry maps the session's socket to its coordinator.
void direct_attach_register(int fd, Server* server, std::uint64_t session);
// The session's socket closed.
void direct_attach_forget(int fd);
// The host is stopping: its sessions take the socket, which closes
// with it. Waits for an in-process frame that is being served.
void direct_attach_forget_server(Server* server);
// send_frame for a request: served in process when `fd` is a
// registered session and the frame allows it, written to the socket
// otherwise.
bool send_request(int fd, FrameType type, std::uint64_t session, std::span<const std::byte> body);

} // namespace aura::bus

#endif
