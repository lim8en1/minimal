#include "minimal/rpc/pending_requests.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace minimal::rpc {

PendingRequests::Registration::Registration(PendingRequests* owner, std::string request_id,
                                            std::uint64_t epoch)
    : owner_(owner), request_id_(std::move(request_id)), epoch_(epoch) {}

PendingRequests::Registration::Registration(Registration&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)),
      request_id_(std::move(other.request_id_)),
      epoch_(other.epoch_) {}

PendingRequests::Registration& PendingRequests::Registration::operator=(
    Registration&& other) noexcept {
    if (this != &other) {
        if (owner_ != nullptr) owner_->Unregister(request_id_);
        owner_ = std::exchange(other.owner_, nullptr);
        request_id_ = std::move(other.request_id_);
        epoch_ = other.epoch_;
    }
    return *this;
}

PendingRequests::Registration::~Registration() {
    if (owner_ != nullptr) owner_->Unregister(request_id_);
}

std::optional<PendingAnswer> PendingRequests::Registration::AwaitResponse(
    std::optional<std::chrono::milliseconds> timeout) {
    if (owner_ == nullptr) return std::nullopt;

    std::unique_lock<std::mutex> lock(owner_->mutex_);
    // Waiting on the SLOT's answer rather than on "was I notified" is what makes
    // resolve-before-await work: by the time this runs the answer may already be
    // sitting in the slot, and a notification-based wait would have missed it and
    // blocked forever.
    auto ready = [this] {
        if (owner_->AnswerIsUnreachable(epoch_)) return true;
        const auto it = owner_->slots_.find(request_id_);
        return it == owner_->slots_.end() || it->second.answer.has_value();
    };
    if (timeout.has_value() && *timeout > std::chrono::milliseconds::zero()) {
        // A timeout that elapses with no answer is indistinguishable here from
        // any other "no answer" outcome -- the check below falls through to
        // the same nullopt every unresolved wakeup produces, deliberately: the
        // caller (WirePermissionChecker / WireConfirmationBroker) already
        // treats nullopt as its one "nobody answered" case.
        owner_->cv_.wait_for(lock, *timeout, ready);
    } else {
        owner_->cv_.wait(lock, ready);
    }

    // Checked again rather than inferred from the predicate: an answer that
    // landed in the same wakeup as a cancellation is still an answer nobody is
    // going to act on, since the turn it belonged to is over.
    if (owner_->AnswerIsUnreachable(epoch_)) return std::nullopt;
    const auto it = owner_->slots_.find(request_id_);
    if (it == owner_->slots_.end()) return std::nullopt;
    return it->second.answer;
}

bool PendingRequests::Registration::Abandoned() const {
    if (owner_ == nullptr) return true;
    std::lock_guard<std::mutex> lock(owner_->mutex_);
    return owner_->AnswerIsUnreachable(epoch_);
}

PendingRequests::Registration PendingRequests::Register(std::string request_id,
                                                         std::optional<v1::ServerEvent> prompt,
                                                         std::size_t expected_kind,
                                                         const std::function<void()>& publish,
                                                         bool turn_scoped) {
    std::uint64_t epoch = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Refused, not registered: a null owner is the moved-from state, which
        // already reads as abandoned everywhere. Shutdown first, for every
        // registration -- the predicate may borrow a session that is being
        // destroyed, and a prompt published now would never be dismissed
        // (Withdraw announces nothing after Shutdown).
        if (shutdown_ || (turn_scoped && TurnOverLocked())) {
            return Registration(nullptr, std::move(request_id), epoch_);
        }
        Slot& slot = slots_[request_id];  // default-constructs an empty slot
        slot.prompt = std::move(prompt);
        slot.expected_kind = expected_kind;
        slot.order = next_order_++;
        epoch = epoch_;
        if (publish) {
            try {
                publish();
            } catch (...) {
                slots_.erase(request_id);  // no Registration will ever release it
                throw;
            }
        }
    }
    NotifyChanged();
    return Registration(this, std::move(request_id), epoch);
}

void PendingRequests::BindTurnCancelled(std::function<bool()> is_cancelled) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Once, before Shutdown: a rebinding could swap the predicate out from
    // under a registration that borrowed the old one's session, and one after
    // Shutdown could borrow a session being destroyed.
    // A flag of its own: an empty predicate is a binding too.
    if (turn_bound_) throw std::logic_error("PendingRequests: the turn predicate is bound once");
    if (shutdown_) throw std::logic_error("PendingRequests: bound after Shutdown");
    turn_cancelled_ = std::move(is_cancelled);
    turn_bound_ = true;
}

bool PendingRequests::TurnOverLocked() const {
    if (!turn_cancelled_) return false;
    try {
        return turn_cancelled_();
    } catch (...) {
        return true;  // cannot say the turn runs: treated as over (see Register)
    }
}

std::vector<v1::ServerEvent> PendingRequests::OpenPrompts() const {
    std::vector<v1::ServerEvent> events;
    DeliverOpenPrompts([&](v1::ServerEvent event) { events.push_back(std::move(event)); });
    return events;
}

void PendingRequests::DeliverOpenPrompts(
    const std::function<void(v1::ServerEvent)>& deliver) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (shutdown_) return;
    std::vector<const Slot*> open;
    for (const auto& [id, slot] : slots_) {
        if (slot.prompt && !slot.answer) open.push_back(&slot);
    }
    std::sort(open.begin(), open.end(),
              [](const Slot* a, const Slot* b) { return a->order < b->order; });
    for (const Slot* slot : open) deliver(*slot->prompt);
}

void PendingRequests::Registration::Withdraw(const std::function<void()>& announce) {
    if (owner_ == nullptr) return;
    // The slot is gone whether or not `announce` throws: told either way.
    const ChangeNotice notice{*owner_};
    PendingRequests* const owner = std::exchange(owner_, nullptr);  // nothing left to unregister
    std::lock_guard<std::mutex> lock(owner->mutex_);
    // Announced only for a prompt still open: one a racing Resolve answered
    // was dismissed by that answer's own broadcast.
    const auto it = owner->slots_.find(request_id_);
    const bool open = it != owner->slots_.end() && !it->second.answer.has_value();
    if (it != owner->slots_.end()) owner->slots_.erase(it);
    if (open && !owner->shutdown_ && announce) announce();
}

bool PendingRequests::Resolve(const std::string& request_id, PendingAnswer answer,
                              const std::function<void()>& on_won) {
    bool won = false;
    // The waiter woken, and told once this call took the slot, even if
    // `on_won` throws after it took it. Neither for an unknown id, a wrong
    // kind or a duplicate: nothing changed that a waiter could see.
    const struct WonNotice {
        PendingRequests& requests;
        const bool& won;
        ~WonNotice() {
            if (!won) return;
            requests.cv_.notify_all();
            requests.NotifyChanged();
        }
    } notice{*this, won};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = slots_.find(request_id);
        if (it == slots_.end()) return false;
        if (it->second.expected_kind != kAnyKind && answer.index() != it->second.expected_kind) {
            return false;  // wrong payload kind: the right answer can still arrive
        }
        // First answer wins. A duplicate is a client retransmitting, not a
        // change of mind, and silently overwriting an answer a worker may
        // already have acted on would be worse than ignoring it. The return
        // value distinguishes the two cases -- S5.3 needs to know whether
        // THIS call was the one that actually answered, so it broadcasts
        // PromptResolvedEvent to dismiss every other subscriber's modal
        // exactly once, not once per client that happened to answer.
        if (!it->second.answer.has_value()) {
            it->second.answer = std::move(answer);
            won = true;
            if (on_won) on_won();
        }
    }
    return won;
}

void PendingRequests::CancelAll() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Bumped, not latched. Every waiter registered in the old generation
        // wakes with nullopt; the next Register() takes the new one and blocks
        // normally, so the turn after a cancel can still ask its questions.
        ++epoch_;
    }
    cv_.notify_all();
}

void PendingRequests::Shutdown() {
    // Freed outside the lock. The block outlives the session for as long as a
    // watch holds it, and no slot can be answered from here on: a waiter
    // reads "no answer" either way, and a late Resolve finds nothing to win
    // (no dismissal into streams that are closing).
    std::unordered_map<std::string, Slot> dropped;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutdown_ = true;
        dropped.swap(slots_);
    }
    cv_.notify_all();
    NotifyChanged();
}

bool PendingRequests::shut_down() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return shutdown_;
}

std::size_t PendingRequests::pending_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.size();
}

void PendingRequests::Unregister(const std::string& request_id) {
    bool open = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = slots_.find(request_id);
        if (it == slots_.end()) return;
        // An answered slot left OpenPrompts() when it was answered.
        open = it->second.prompt.has_value() && !it->second.answer.has_value();
        slots_.erase(it);
    }
    if (open) NotifyChanged();
}

}  // namespace minimal::rpc
