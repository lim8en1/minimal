#include "minimal/client/plugins/host_seams.hpp"

#include "minimal/client/config_file_io.hpp"
#include "minimal/client/plugins/core_registrations.hpp"

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <limits>
#include <cerrno>
#include <chrono>
#include <stdexcept>
#include <utility>

#include <grpcpp/client_context.h>

#include "minimal/client/command_line.hpp"
#include "minimal/client/ui_policy.hpp"
#include "minimal/client/state.hpp"
#include "minimal/common/logger.hpp"
#include "minimal/v1/session_service.pb.h"

namespace minimal::client::plugins {

// --- ClientApi's defaulted session-management calls ------------------------------
// Out of line because each returns an optional wire type, which host.hpp only
// forward-declares; see the header for what they mean.

std::optional<v1::ListRetentionClassesResponse> ClientApi::RetentionClasses(std::string* error) {
    if (error != nullptr) *error = "retention is not available";
    return std::nullopt;
}

std::optional<v1::SessionSummary> ClientApi::SetSessionRetention(
    const std::string& session_id, const std::string& retention_class, std::string* error) {
    (void)session_id;
    (void)retention_class;
    if (error != nullptr) *error = "retention is not available";
    return std::nullopt;
}

std::optional<v1::ListGroupsResponse> ClientApi::ListGroups(bool include_all_dirs,
                                                            std::string* error) {
    (void)include_all_dirs;
    if (error != nullptr) *error = "groups are not available";
    return std::nullopt;
}

namespace {

// --- HostAttentionSink --------------------------------------------------------

class HostAttentionSink final : public AttentionSink {
public:
    HostAttentionSink(AttentionState* state, HostUi* ui) : state_(state), ui_(ui) {}

    // No state (a host without a tab bar): ignored, no frame asked for.
    void RaiseTab(const std::string& session_id) override {
        if (state_ == nullptr) return;
        state_->RaiseTab(session_id);
        Redraw();
    }
    void ClearTab(const std::string& session_id) override {
        if (state_ == nullptr) return;
        state_->ClearTab(session_id);
        Redraw();
    }

private:
    void Redraw() {
        if (ui_ != nullptr) ui_->RequestRedraw();
    }
    AttentionState* state_;  // host-owned; may be null when the seam is not offered
    HostUi* ui_;             // likewise; null: no repaint request
};

// --- HostClientApi --------------------------------------------------------------

class HostClientApi final : public ClientApi {
public:
    explicit HostClientApi(SessionClient* client) : client_(client) {}

    std::optional<MessagePage> GetMessages(const std::string& session_id,
                                           std::optional<std::int64_t> before_seq,
                                           int limit) override {
        if (client_ == nullptr) return std::nullopt;

        // Bounded, like core's own scrollback refresh: a wedged server costs
        // the caller one failed page, never a hung thread.
        const auto result = client_->GetMessages(session_id, before_seq, limit);
        if (!result.status.ok()) return std::nullopt;
        const v1::GetMessagesResponse& response = result.response;

        MessagePage page;
        for (const auto& stored : response.messages()) {
            page.messages.push_back(stored);
        }
        page.has_more = response.has_more();
        page.pruned = response.pruned();
        for (const auto& compaction : response.compactions()) {
            page.compactions.push_back(compaction);
        }
        return page;
    }

    std::optional<std::string> PluginCall(const std::string& plugin_name,
                                          const std::string& method,
                                          const std::string& json_payload) override {
        if (client_ == nullptr) return std::nullopt;
        const auto result = client_->PluginCall(plugin_name, method, json_payload);
        if (!result.status.ok()) {
            // The seam answers nullopt alone: the reason goes to the log,
            // or a slow or refused call failed with nothing to say why.
            minimal::common::DefaultLogger().warn("plugin call {}.{} failed: {}", plugin_name,
                                                  method, result.status.error_message());
            return std::nullopt;
        }
        return result.payload;
    }

    std::optional<v1::ListModelsResponse> ListModels(bool refresh_discovery,
                                                     std::string* error) override {
        if (client_ == nullptr) {
            if (error != nullptr) *error = "not connected to a server";
            return std::nullopt;
        }
        auto result = client_->ListModels({.refresh_discovery = refresh_discovery});
        if (!result.status.ok()) {
            if (error != nullptr) *error = result.status.error_message();
            return std::nullopt;
        }
        return std::move(result.response);
    }

    std::string ProjectRoot() const override { return CurrentProjectRootOrEmpty(); }

    std::optional<v1::ListAgentPresetsResponse> ListAgentPresets(std::string* error) override {
        if (client_ == nullptr) {
            if (error != nullptr) *error = "not connected to a server";
            return std::nullopt;
        }
        // The client's cwd: the same project root session creation sends.
        auto result = client_->ListAgentPresets(CurrentProjectRootOrEmpty());
        if (!result.status.ok()) {
            if (error != nullptr) *error = result.status.error_message();
            return std::nullopt;
        }
        return std::move(result.response);
    }

    std::optional<v1::ListSessionsResponse> ListSessions(const SessionQuery& query,
                                                         std::string* error) override {
        if (client_ == nullptr) {
            if (error != nullptr) *error = "not connected to a server";
            return std::nullopt;
        }
        SessionClient::ListSessionsOptions options;
        options.project_root = CurrentProjectRootOrEmpty();
        options.include_all_dirs = query.include_all_dirs;
        if (query.limit > 0) options.limit = query.limit;
        options.before_updated_at = query.before_updated_at;
        options.before_id = query.before_id;
        options.roots_only = query.roots_only;
        options.group_id = query.group_id;
        options.children_of = query.children_of;
        options.live_states = query.live_states;
        options.outcomes = query.outcomes;
        options.agent_presets = query.agent_presets;
        options.root_session_id = query.root_session_id;
        // A group's members, a session's children and a unit's sessions come
        // from any project (SessionQuery's contract).
        if (!query.group_id.empty() || !query.children_of.empty() ||
            !query.root_session_id.empty()) {
            options.include_all_dirs = true;
        }
        auto result = client_->ListSessions(options);
        if (!result.status.ok()) {
            if (error != nullptr) *error = result.status.error_message();
            return std::nullopt;
        }
        return std::move(result.response);
    }

    std::optional<v1::ListRetentionClassesResponse> RetentionClasses(std::string* error) override {
        if (client_ == nullptr) {
            if (error != nullptr) *error = "not connected to a server";
            return std::nullopt;
        }
        auto result = client_->ListRetentionClasses();
        if (!result.status.ok()) {
            if (error != nullptr) *error = result.status.error_message();
            return std::nullopt;
        }
        return std::move(result.response);
    }

    std::optional<v1::SessionSummary> SetSessionRetention(const std::string& session_id,
                                                          const std::string& retention_class,
                                                          std::string* error) override {
        if (client_ == nullptr) {
            if (error != nullptr) *error = "not connected to a server";
            return std::nullopt;
        }
        auto result = client_->UpdateSessionRetention(session_id, retention_class);
        if (!result.status.ok()) {
            if (error != nullptr) *error = result.status.error_message();
            return std::nullopt;
        }
        return std::move(result.response);
    }

    std::optional<v1::ListGroupsResponse> ListGroups(bool include_all_dirs,
                                                     std::string* error) override {
        if (client_ == nullptr) {
            if (error != nullptr) *error = "not connected to a server";
            return std::nullopt;
        }
        auto result = client_->ListGroups(include_all_dirs ? std::string() : CurrentProjectRootOrEmpty(),
                                          include_all_dirs);
        if (!result.status.ok()) {
            if (error != nullptr) *error = result.status.error_message();
            return std::nullopt;
        }
        return std::move(result.response);
    }

    bool SetGroupRetention(const std::string& group_id, const std::string& retention_class,
                           std::string* error) override {
        if (client_ == nullptr) {
            if (error != nullptr) *error = "not connected to a server";
            return false;
        }
        v1::UpdateGroupRequest request;
        request.mutable_group()->set_ref(group_id);
        // As DeleteGroup sends it: a group named rather than by id resolves
        // in this project.
        request.mutable_group()->set_project_root(CurrentProjectRootOrEmpty());
        request.set_retention_class(retention_class);
        const auto result = client_->UpdateGroup(request);
        if (!result.status.ok() && error != nullptr) *error = result.status.error_message();
        return result.status.ok();
    }

    bool DeleteGroup(const std::string& group_id, std::string* error) override {
        if (client_ == nullptr) {
            if (error != nullptr) *error = "not connected to a server";
            return false;
        }
        const auto result = client_->DeleteGroup(group_id, CurrentProjectRootOrEmpty());
        if (!result.status.ok() && error != nullptr) *error = result.status.error_message();
        return result.status.ok();
    }

    bool DeleteSession(const std::string& session_id, std::string* error) override {
        if (client_ == nullptr) {
            if (error != nullptr) *error = "not connected to a server";
            return false;
        }
        const auto status = client_->DeleteSession(session_id);
        if (!status.ok() && error != nullptr) *error = status.error_message();
        return status.ok();
    }

    SubscribeOutcome PluginSubscribe(const std::string& plugin_name, const std::string& method,
                                     const std::string& json_payload,
                                     const std::function<bool(const std::string&)>& on_payload) override {
        if (client_ == nullptr) return SubscribeOutcome::kError;
        // Blocking on the CALLING thread -- a plugin subscribing is blocking
        // its own thread by choice; the host never subscribes for it.
        grpc::Status status;
        const auto outcome = client_->PluginSubscribe(plugin_name, method, json_payload,
                                                      on_payload, &status);
        // kCancelled is the subscriber's own stop (its callback said false).
        // A call this client cancelled -- quit's teardown sweep, which leaves
        // the call kError with CANCELLED -- is no fault either: every
        // subscription ends that way on every quit, and the plugin is told
        // it as the stop it is (the contract's kCancelled, as a subscribe
        // made after the sweep answers), not as an error to log or retry. A
        // cancel from the server still warns.
        if (outcome == SubscribeOutcome::kError &&
            status.error_code() == grpc::StatusCode::CANCELLED &&
            client_->SubscriptionsCancelled()) {
            minimal::common::DefaultLogger().debug("plugin subscription {}/{} cancelled",
                                                   plugin_name, method);
            return SubscribeOutcome::kCancelled;
        }
        if (outcome == SubscribeOutcome::kError) {
            minimal::common::DefaultLogger().warn("plugin subscription {}/{} ended in error: {}",
                                                  plugin_name, method, status.error_message());
        }
        return outcome;
    }

private:
    SessionClient* client_;  // host-owned; the one channel, never a plugin's
};

}  // namespace

// --- HostFocusProvider ----------------------------------------------------------

void HostFocusProvider::Attach(AppState* app) {
    std::unique_lock lk(mtx_);
    app_ = app;
}

void HostFocusProvider::AttachReads(UiReads reads) {
    std::unique_lock lk(mtx_);
    reads_ = std::move(reads);
}

std::vector<KeyBindingInfo> HostFocusProvider::KeyBindings() const {
    std::shared_lock lk(mtx_);
    return reads_.key_bindings ? reads_.key_bindings() : std::vector<KeyBindingInfo>{};
}

std::vector<CommandCatalogEntry> HostFocusProvider::CommandCatalog() const {
    std::shared_lock lk(mtx_);
    return reads_.command_catalog ? reads_.command_catalog() : std::vector<CommandCatalogEntry>{};
}

bool HostFocusProvider::WriteToTerminal(std::string_view bytes) {
    // The contract's "no terminal": output redirected, nothing to copy into.
    if (::isatty(STDOUT_FILENO) == 0) return false;
    return WriteAllToFd(STDOUT_FILENO, bytes);
}

void HostActionKeys::Attach(MatchFn matches, KeyForFn key_for) {
    const std::unique_lock lock(mtx_);
    matches_ = std::move(matches);
    key_for_ = std::move(key_for);
}

bool HostActionKeys::Matches(std::string_view action, const ftxui::Event& event) const {
    const std::shared_lock lock(mtx_);
    return matches_ && matches_(action, event);
}

std::string HostActionKeys::KeyFor(std::string_view action) const {
    const std::shared_lock lock(mtx_);
    return key_for_ ? key_for_(action) : std::string();
}

bool WriteAllToFd(int fd, std::string_view bytes) {
    // ONE deadline for the whole write: a tty that drains a byte at a time
    // would otherwise restart the wait on every EAGAIN, unbounded in total.
    const auto deadline = std::chrono::steady_clock::now() + kTerminalWriteStall;
    while (!bytes.empty()) {
        // Asked before every write, not only after an EAGAIN: the terminal's
        // fd is normally BLOCKING, and a write to a full one waits in the
        // kernel with no deadline at all. Writable means room for a small
        // write, so each one is at most kTerminalWriteChunk.
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) return false;
        pollfd writable{fd, POLLOUT, 0};
        const int ready = ::poll(&writable, 1, static_cast<int>(left.count()));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0 || (writable.revents & POLLOUT) == 0) return false;
        const ssize_t n =
            ::write(fd, bytes.data(), std::min<std::size_t>(bytes.size(), kTerminalWriteChunk));
        if (n > 0) {
            bytes.remove_prefix(static_cast<std::size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        // A non-blocking tty that filled meanwhile: the poll above waits for
        // it to drain (within the deadline) rather than spin on write().
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        // An error, or a write that took nothing: retrying cannot help.
        return false;
    }
    return true;
}

std::shared_ptr<const TabActivitySnapshot> HostFocusProvider::Activity() const {
    std::shared_lock lk(mtx_);
    if (reads_.activity) {
        if (auto snapshot = reads_.activity()) return snapshot;
    }
    return HostUi::Activity();
}

ModelCatalogStatus HostFocusProvider::ModelCatalog() const {
    std::shared_lock lk(mtx_);
    return reads_.model_catalog ? reads_.model_catalog() : HostUi::ModelCatalog();
}

std::vector<ClientPluginInfo> HostFocusProvider::ClientPlugins() const {
    std::shared_lock lk(mtx_);
    return reads_.client_plugins ? reads_.client_plugins() : std::vector<ClientPluginInfo>{};
}

std::optional<std::chrono::steady_clock::time_point> HostFocusProvider::LastKeyAt() const {
    std::shared_lock lk(mtx_);
    return reads_.last_key ? reads_.last_key() : std::nullopt;
}

std::vector<std::string> HostFocusProvider::ThemeNames() const {
    std::shared_lock lk(mtx_);
    return reads_.theme_names ? reads_.theme_names() : std::vector<std::string>{};
}

void HostFocusProvider::Detach() {
    std::unique_lock lk(mtx_);
    app_ = nullptr;
    reads_ = {};
}

std::string HostFocusProvider::FocusedSessionId() const {
    // Refuses until Attach, or once Detach has run (see the header): "" is
    // the interface's own "no focus knowledge" answer, not a distinct
    // condition. Held for the whole call: see Detach()'s comment for why
    // this is what makes it a real barrier, not just a racy null-out.
    std::shared_lock lk(mtx_);
    if (app_ == nullptr) return {};
    return app_->FocusedSessionId();
}

std::vector<TabInfo> HostFocusProvider::Tabs() const {
    std::shared_lock lk(mtx_);
    if (app_ == nullptr) return {};
    // LIGHT snapshots only (include_tool_output=false): a focus poller needs
    // identity and names, never tool buffers -- the same reason the tools
    // panel reads the light table (state.hpp track R).
    std::vector<TabInfo> out;
    for (const auto& tab : app_->GetAllTabs(/*include_tool_output=*/false)) {
        TabInfo info;
        info.tab_id = tab.tab_id;
        info.session_id = tab.session_id;
        info.display_name = tab.display_name;
        info.model = tab.model;
        info.agent_preset = tab.agent_preset;
        info.view_id = tab.view_id;
        if (tab.is_focused) {
            out.insert(out.begin(), std::move(info));
        } else {
            out.push_back(std::move(info));
        }
    }
    return out;
}

void HostFocusProvider::RequestRedraw() {
    std::shared_lock lk(mtx_);
    if (app_ != nullptr) app_->NotifyExternalUpdate();   // an atomic bump; never blocks
}

namespace {

std::int64_t SteadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

void HostFocusProvider::RequestRedrawAfter(std::chrono::milliseconds delay) {
    // Saturated: a huge delay overflowed the sum (undefined behaviour); it
    // means "never soon", which the largest due time says.
    const std::int64_t now = SteadyNowMs();
    const std::int64_t wait = std::clamp<std::int64_t>(
        delay.count(), 0, std::numeric_limits<std::int64_t>::max() - now);
    const std::int64_t due = now + wait;
    std::int64_t current = redraw_due_ms_.load();
    // Keep the earliest: a later request must not postpone an earlier one.
    while ((current == 0 || due < current) &&
           !redraw_due_ms_.compare_exchange_weak(current, due)) {
    }
}

bool HostFocusProvider::TakeRedrawDue() {
    const std::int64_t due = redraw_due_ms_.load();
    if (due == 0 || SteadyNowMs() < due) return false;
    std::int64_t expected = due;
    redraw_due_ms_.compare_exchange_strong(expected, 0);
    return true;
}

void HostCodeHighlighter::Attach(const CodeHighlighter* target) {
    const std::unique_lock lock(mtx_);
    target_ = target;
}

ftxui::Elements HostCodeHighlighter::Highlight(std::string_view code, std::string_view language,
                                               std::size_t block_id) const {
    const std::shared_lock lock(mtx_);
    if (const CodeHighlighter* target = target_) {
        return target->Highlight(code, language, block_id);
    }
    ftxui::Elements lines;
    std::size_t start = 0;
    while (start <= code.size()) {
        const std::size_t end = code.find('\n', start);
        lines.push_back(ftxui::text(std::string(
            code.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start))));
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return lines;
}

std::string HostCodeHighlighter::CanonicalLanguageFor(std::string_view language) const {
    const std::shared_lock lock(mtx_);
    const CodeHighlighter* target = target_;
    return target != nullptr ? target->CanonicalLanguageFor(language) : std::string();
}

void HostFocusProvider::Enqueue(ViewRequest request) {
    {
        std::lock_guard lk(requests_mtx_);
        requests_.push_back(std::move(request));
    }
    RequestRedraw();   // the frame that applies it
}

void HostFocusProvider::ShowView(const std::string& view_id) {
    Enqueue({ViewRequest::Op::kShow, view_id});
}

void HostFocusProvider::CloseView(const std::string& view_id) {
    Enqueue({ViewRequest::Op::kClose, view_id});
}

void HostFocusProvider::SetPanelVisible(const std::string& view_id, bool visible) {
    Enqueue({ViewRequest::Op::kSetPanelVisible, view_id, visible});
}

void HostFocusProvider::FocusPanel(const std::string& view_id) {
    Enqueue({ViewRequest::Op::kFocusPanel, view_id});
}

class HostFocusProvider::BoundUi final : public HostUi {
public:
    BoundUi(HostFocusProvider& host, std::string plugin) : host_(host), plugin_(std::move(plugin)) {}
    void RequestRedraw() override { host_.RequestRedraw(); }
    void ShowView(const std::string& view_id) override {
        host_.Enqueue({ViewRequest::Op::kShow, view_id, true, plugin_});
    }
    void CloseView(const std::string& view_id) override {
        host_.Enqueue({ViewRequest::Op::kClose, view_id, true, plugin_});
    }
    void SetPanelVisible(const std::string& view_id, bool visible) override {
        host_.Enqueue({ViewRequest::Op::kSetPanelVisible, view_id, visible, plugin_});
    }
    void FocusPanel(const std::string& view_id) override {
        host_.Enqueue({ViewRequest::Op::kFocusPanel, view_id, true, plugin_});
    }
    std::vector<KeyBindingInfo> KeyBindings() const override { return host_.KeyBindings(); }
    std::vector<CommandCatalogEntry> CommandCatalog() const override {
        return host_.CommandCatalog();
    }
    std::vector<std::string> ThemeNames() const override { return host_.ThemeNames(); }
    std::vector<ClientPluginInfo> ClientPlugins() const override { return host_.ClientPlugins(); }
    std::shared_ptr<const TabActivitySnapshot> Activity() const override {
        return host_.Activity();
    }
    ModelCatalogStatus ModelCatalog() const override { return host_.ModelCatalog(); }
    bool WriteToTerminal(std::string_view bytes) override { return host_.WriteToTerminal(bytes); }
    void RequestRedrawAfter(std::chrono::milliseconds delay) override {
        host_.RequestRedrawAfter(delay);
    }
    int PanelRows() const override { return host_.PanelRows(); }
    int MainColumns() const override { return host_.MainColumns(); }
    std::optional<std::chrono::steady_clock::time_point> LastKeyAt() const override {
        return host_.LastKeyAt();
    }
    nlohmann::json LoadState() const override {
        if (host_.state_dir_.empty() || !StateNameUsable()) return nullptr;
        std::string text;
        if (!TryReadConfigFile(StatePath(), &text)) return nullptr;
        // A corrupt or empty file is "no state" (null, the documented
        // answer), not the parser's `discarded` value: it compares unequal
        // to null, and a consumer that only checks is_null() took it for
        // state.
        auto state = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        return state.is_discarded() ? nlohmann::json(nullptr) : state;
    }
    bool SaveState(const nlohmann::json& state) override {
        if (host_.state_dir_.empty()) return false;
        if (!StateNameUsable()) {
            common::DefaultLogger().warn(
                "client plugin '{}': its name is not a file name, so its state is not saved",
                plugin_);
            return false;
        }
        std::error_code ec;
        std::filesystem::create_directories(host_.state_dir_, ec);
        // dump throws type_error on a string that is not UTF-8; the plugin's
        // state is whatever it built, and SaveState answers false rather
        // than throwing into the view that asked.
        std::string serialized;
        try {
            serialized = state.dump(2);
        } catch (const nlohmann::json::exception& error) {
            common::DefaultLogger().warn("client plugin '{}': its state is not serializable: {}",
                                         plugin_, error.what());
            return false;
        }
        if (!WriteConfigFileAtomic(StatePath(), serialized)) {
            common::DefaultLogger().warn("client plugin '{}': could not save its state to {}",
                                         plugin_, StatePath().string());
            return false;
        }
        return true;
    }

private:
    std::filesystem::path StatePath() const { return host_.state_dir_ / (plugin_ + ".json"); }
    // The file is <state dir>/<plugin name>.json: a name that is not one
    // plain path component ("a/b", "..") would land outside the state dir
    // or in a directory nobody created.
    bool StateNameUsable() const {
        return !plugin_.empty() && plugin_ != "." && plugin_ != ".." &&
               plugin_.find('/') == std::string::npos && plugin_.find('\0') == std::string::npos;
    }

    HostFocusProvider& host_;
    std::string plugin_;
};

HostFocusProvider::HostFocusProvider() = default;
HostFocusProvider::~HostFocusProvider() = default;

HostUi* HostFocusProvider::UiFor(const std::string& plugin_name) {
    std::lock_guard lk(bound_mtx_);
    auto& slot = bound_[plugin_name];
    if (slot == nullptr) slot = std::make_unique<BoundUi>(*this, plugin_name);
    return slot.get();
}

std::vector<ViewRequest> HostFocusProvider::TakeViewRequests() {
    std::lock_guard lk(requests_mtx_);
    std::vector<ViewRequest> out;
    out.swap(requests_);
    return out;
}

std::unique_ptr<AttentionSink> MakeHostAttentionSink(AttentionState* state, HostUi* ui) {
    return std::make_unique<HostAttentionSink>(state, ui);
}

std::unique_ptr<ClientApi> MakeHostClientApi(SessionClient* client) {
    return std::make_unique<HostClientApi>(client);
}

namespace {

class HostWidgetKit final : public WidgetKit {
public:
    explicit HostWidgetKit(const WidgetKitRegistry& registry) : registry_(registry) {}

    ftxui::Component FilterableMenuModal(
        std::function<std::vector<MenuRow>(const std::string& filter)> build_rows,
        const FilterableMenuSpec& spec, FilterableMenuCallbacks callbacks,
        const Theme& theme) const override {
        return Kit().FilterableMenuModal(std::move(build_rows), spec, std::move(callbacks), theme);
    }
    ftxui::Component SchemaForm(std::function<SchemaFormState()> source,
                                SchemaFormCallbacks callbacks, const Theme& theme) const override {
        return Kit().SchemaForm(std::move(source), std::move(callbacks), theme);
    }
    ftxui::Element ModalFrame(const Theme& theme, const std::string& title,
                              ftxui::Elements rows, ftxui::Elements pinned,
                              const std::string& footer, ModalAccent accent) const override {
        return Kit().ModalFrame(theme, title, std::move(rows), std::move(pinned), footer, accent);
    }
    ftxui::Element ModalRule(const Theme& theme) const override { return Kit().ModalRule(theme); }
    ftxui::Component ModelSelector(ModelSelectorSpec spec, ModelSelectorCallbacks callbacks,
                                   const Theme& theme) const override {
        return Kit().ModelSelector(std::move(spec), std::move(callbacks), theme);
    }
    ftxui::Component ListView(std::shared_ptr<ListModel> model, ListViewSpec spec,
                              ListViewCallbacks callbacks, const Theme& theme) const override {
        return Kit().ListView(std::move(model), std::move(spec), std::move(callbacks), theme);
    }
    ftxui::Component ListFinder(std::shared_ptr<ListModel> model, ListViewSpec spec,
                                ListViewCallbacks callbacks, const Theme& theme) const override {
        return Kit().ListFinder(std::move(model), std::move(spec), std::move(callbacks), theme);
    }

private:
    // Throws while the slot is empty -- only during registration, where the
    // plugin's own guard contains it.
    const WidgetKit& Kit() const {
        const WidgetKit* kit = registry_.get();
        if (kit == nullptr) throw std::logic_error("the widget kit is not available during registration");
        return *kit;
    }

    const WidgetKitRegistry& registry_;
};

}  // namespace

HostMarkdownEngine::HostMarkdownEngine(const MarkdownEngineRegistry& registry)
    : registry_(&registry), plain_(MakePlainMarkdownEngine()) {}

void HostMarkdownEngine::Detach() {
    const std::unique_lock lock(mtx_);
    registry_ = nullptr;
}

ftxui::Element HostMarkdownEngine::Render(std::string_view markdown_text,
                                          const Theme& theme) const {
    const std::shared_lock lock(mtx_);
    return Engine().Render(markdown_text, theme);
}

ftxui::Element HostMarkdownEngine::RenderWith(std::string_view markdown_text, const Theme& theme,
                                              const MarkdownOptions& options) const {
    const std::shared_lock lock(mtx_);
    return Engine().RenderWith(markdown_text, theme, options);
}

std::unique_ptr<MarkdownEngine::Stream> HostMarkdownEngine::MakeStream() const {
    const std::shared_lock lock(mtx_);
    return Engine().MakeStream();
}

const MarkdownEngine& HostMarkdownEngine::Engine() const {
    const MarkdownEngineRegistry* registry = registry_;
    if (registry == nullptr) return *plain_;   // detached: its registry is going
    const MarkdownEngine* engine = registry->get();
    // Throws while the slot is empty -- only during registration.
    if (engine == nullptr) throw std::logic_error("no markdown engine during registration");
    return *engine;
}

std::unique_ptr<WidgetKit> MakeHostWidgetKit(const WidgetKitRegistry& registry) {
    return std::make_unique<HostWidgetKit>(registry);
}

std::unique_ptr<HostFocusProvider> MakeHostFocusProvider() {
    return std::make_unique<HostFocusProvider>();
}

void HostActionQueue::InsertPrompt(const std::string& text) {
    Enqueue([text](HostActions& host) { host.InsertPrompt(text); });
}

void HostActionQueue::SetTheme(const std::string& name) {
    Enqueue([name](HostActions& host) { host.SetTheme(name); });
}

void HostActionQueue::ChooseAgent(const std::string& name) {
    Enqueue([name](HostActions& host) { host.ChooseAgent(name); });
}

void HostActionQueue::ChooseModel(const std::string& ref) {
    Enqueue([ref](HostActions& host) { host.ChooseModel(ref); });
}

void HostActionQueue::ChooseDefaultModel(const std::string& default_ref) {
    Enqueue([default_ref](HostActions& host) { host.ChooseDefaultModel(default_ref); });
}

void HostActionQueue::ChooseDefaultAgent(const std::string& default_name) {
    Enqueue([default_name](HostActions& host) { host.ChooseDefaultAgent(default_name); });
}

void HostActionQueue::SetSubagentModel(const std::string& ref) {
    Enqueue([ref](HostActions& host) { host.SetSubagentModel(ref); });
}

void HostActionQueue::NewTab() {
    Enqueue([](HostActions& host) { host.NewTab(); });
}

void HostActionQueue::OpenSession(const std::string& session_id, bool is_live) {
    Enqueue([session_id, is_live](HostActions& host) { host.OpenSession(session_id, is_live); });
}

void HostActionQueue::SelectMember(const std::string& session_id) {
    Enqueue([session_id](HostActions& host) { host.SelectMember(session_id); });
}

void HostActionQueue::PopOut(const std::string& session_id) {
    Enqueue([session_id](HostActions& host) { host.PopOut(session_id); });
}

void HostActionQueue::StopMember(const std::string& session_id) {
    Enqueue([session_id](HostActions& host) { host.StopMember(session_id); });
}

void HostActionQueue::TerminateMember(const std::string& session_id) {
    Enqueue([session_id](HostActions& host) { host.TerminateMember(session_id); });
}

void HostActionQueue::SetClientPluginEnabled(const std::string& id, bool enabled,
                                             std::function<void(const std::string&)> done) {
    Enqueue([id, enabled, done = std::move(done)](HostActions& host) {
        host.SetClientPluginEnabled(id, enabled, done);
    });
}

void HostActionQueue::Enqueue(std::function<void(HostActions&)> action) {
    {
        std::lock_guard lk(mtx_);
        queued_.push_back(std::move(action));
    }
    if (ui_ != nullptr) ui_->RequestRedraw();  // the frame that applies it
}

void HostActionQueue::ApplyTo(HostActions& host) {
    std::vector<std::function<void(HostActions&)>> taken;
    {
        std::lock_guard lk(mtx_);
        taken.swap(queued_);
    }
    for (auto& action : taken) {
        // The TUI's verb calls back into plugin code (SetClientPluginEnabled's
        // `done`): a throw drops that one action, never the loop thread's
        // event handler and with it the TUI.
        try {
            action(host);
        } catch (const std::exception& error) {
            common::DefaultLogger().warn("plugin host action threw: {}", error.what());
        } catch (...) {
            common::DefaultLogger().warn("plugin host action threw a non-standard exception");
        }
    }
}

}  // namespace minimal::client::plugins
