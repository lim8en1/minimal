// cost-tracker -- per-session token usage and estimated cost.
//
// Five seams, one owner, one store:
//   - the SessionObserver records every completed turn (the store's only
//     writer) and feeds every provider round into the in-flight provisional
//     total, so a live UI can show usage MID-turn -- subagent runs included
//     -- without waiting for the turn to end;
//   - /cost renders a session's (or every session's) totals as text, its
//     run group's split by member with `/cost group` (group_spend.hpp), and
//     every session's spend by local period with `/cost by` (spend.hpp),
//     either narrowed to one project tree with `/cost project`;
//   - "cost-tracker.tracking" exposes read-only totals to other server-side
//     plugins through the §2.2 service channel;
//   - "cost-tracker.rpc" serves the same state as JSON over the generic
//     PluginCall channel -- the data path cost-view and `minimal plugin
//     call` consume -- including the on-demand refresh_rates and the
//     "spend" report;
//   - the startup auto-refresh (rates_refresh.hpp) fetches the configured
//     rate_sources' pricing snapshots when the cached ones are older than
//     CostSettings::rates_refresh_days -- the opt-in network rule's
//     replacement, bounded and background, with the join parked on the
//     RatesRefresherOwner observer.
// All of them resolve prices through the same RateTable, so a report can never
// disagree with itself, and the command-free sibling of the checklist shape:
// the model has no tool here because cost is the operator's business.
//
// COST IS DERIVED, NOT REQUESTED. Nothing in the agent loop or the provider
// changes; the observer is the sanctioned push channel for exactly this
// (ARCHITECTURE.md names usage tracking among SessionObserver's uses, and
// TurnSummary::model exists so a per-model rate is resolvable at all).
//
// PRICING. config > each fetched rate source in list order > bundled: the
// user's "rates" slice in plugins.json, the snapshots of rate_sources
// (OpenRouter then LiteLLM by default, each cached by the startup
// auto-refresh or the .rpc service's refresh_rates), and the seeded cost-rates.json in the
// config dir (bundled/ treatment: user-editable text, never overwritten,
// never compiled in). Keys are model ids -- the ccusage convention. A model with no rate
// anywhere, and a turn whose usage the backend reported as all zeros (the
// known proxy gap), render as "unknown", never as $0.00.
//
// LIFETIME. History blobs survive session termination and are NOT purged on
// OnSessionEnded (a resumed session keeps its history), nor on
// OnSessionDeleted: the spend record outlives the session (cost_store.hpp).

#include "minimal/agent/round_gate.hpp"
#include "minimal/agent/session_observer_registry.hpp"
#include "minimal/commands/command_registry.hpp"
#include "minimal/common/config_paths.hpp"
#include "minimal/common/plugin_config_label.hpp"
#include "minimal/common/plugin_config_schema.hpp"
#include "minimal/plugins/config_check.hpp"
#include "minimal/plugins/plugin_abi.h"
#include "minimal/plugins/plugin_endpoint.hpp"
#include "minimal/plugins/plugin_rpc.hpp"
#include "minimal/plugins/service_registry.hpp"

#include <fstream>
#include <algorithm>
#include <chrono>
#include <memory>

#include "budget_gate.hpp"
#include "cost_command.hpp"
#include "cost_observer.hpp"
#include "cost_settings.hpp"
#include "cost_store.hpp"
#include "cost_tracking_service.hpp"
#include "cost_tracking_service_impl.hpp"
#include "endpoint.hpp"
#include "group_spend.hpp"
#include "project_scope.hpp"
#include "in_flight.hpp"
#include "rates_refresh.hpp"
#include "rpc_service.hpp"
#include "session_index.hpp"
#include "totals_hub.hpp"

namespace {

constexpr char kBundledRatesFile[] = "cost-rates.json";

// One set of process-lifetime statics, constructed at whichever hook runs
// first -- the checklist pattern. The store's storage pointer and the rate
// sources are fixed at registration; nothing else mutates them.
std::shared_ptr<minimal::cost_tracker::CostStore>& SharedStore() {
    static std::shared_ptr<minimal::cost_tracker::CostStore> store;
    return store;
}

std::shared_ptr<minimal::cost_tracker::InFlightUsage>& SharedInFlight() {
    static std::shared_ptr<minimal::cost_tracker::InFlightUsage> in_flight;
    return in_flight;
}

std::shared_ptr<minimal::cost_tracker::RateTable>& SharedRates() {
    static std::shared_ptr<minimal::cost_tracker::RateTable> rates;
    return rates;
}

std::shared_ptr<minimal::cost_tracker::CostSettings>& SharedSettings() {
    static std::shared_ptr<minimal::cost_tracker::CostSettings> settings;
    return settings;
}

// The resolver rate_sources' api_key references bind through -- kept for
// reconfigure, which gets no context. Null when the host provides none.
const minimal::config::SecretResolver*& SharedSecrets() {
    static const minimal::config::SecretResolver* secrets = nullptr;
    return secrets;
}

std::shared_ptr<minimal::cost_tracker::SessionIndex>& SharedIndex() {
    static std::shared_ptr<minimal::cost_tracker::SessionIndex> index;
    return index;
}

std::shared_ptr<minimal::cost_tracker::CostRpcService>& SharedRpc() {
    static std::shared_ptr<minimal::cost_tracker::CostRpcService> rpc;
    return rpc;
}

// Which run group a session is in, and its members (group_spend.hpp): the
// budget gate, /cost group and the RPC's totals {"group"} ask through it.
minimal::cost_tracker::GroupDirectory& SharedGroups() {
    static minimal::cost_tracker::GroupDirectory groups;
    return groups;
}

// Older histories' projects, from the session database: ONE instance, so the
// RPC and /cost share its once-per-process listing (project_scope.hpp).
minimal::cost_tracker::StoredProjects& SharedStoredProjects() {
    static minimal::cost_tracker::StoredProjects stored;
    return stored;
}

// The totals push hub. Same teardown discipline as the refresher below: its
// worker reads the store, so Shutdown() runs from TotalsHubOwner's
// destructor, never from a static destructor after plugin_storage is gone.
std::shared_ptr<minimal::cost_tracker::TotalsHub>& SharedHub() {
    static std::shared_ptr<minimal::cost_tracker::TotalsHub> hub;
    return hub;
}

// The spend ceilings' round gate, shared so a live reconfigure reaches the
// registered instance (SetMaxSessionUsd).
std::shared_ptr<minimal::cost_tracker::BudgetGate>& SharedBudgetGate() {
    static std::shared_ptr<minimal::cost_tracker::BudgetGate> gate;
    return gate;
}

// The startup auto-refresh. Not destroyed with the process: Shutdown() runs
// from RatesRefresherOwner's destructor (see below), while the worker can
// still see a living PluginStorage; a static destructor would join after
// plugin_storage is gone.
std::shared_ptr<minimal::cost_tracker::RatesRefresher>& SharedRefresher() {
    static std::shared_ptr<minimal::cost_tracker::RatesRefresher> refresher;
    return refresher;
}

// The bundled snapshot, read from the config dir -- the seeded file the user
// may edit, never a copy compiled into the .so. A missing or malformed file
// is a missing tier, not an error: pricing then comes from the config slice
// or a fetch, and unpriced models render as "unknown".
nlohmann::json LoadBundledRates() {
    const auto path = minimal::common::ConfigDir() / kBundledRatesFile;
    std::ifstream in(path);
    if (!in) return nlohmann::json::object();
    try {
        nlohmann::json document = nlohmann::json::parse(in);
        if (document.is_object()) {
            if (const auto it = document.find("models");
                it != document.end() && it->is_object()) {
                return *it;
            }
        }
    } catch (const std::exception&) {
        // Degrade below.
    }
    return nlohmann::json::object();
}

void EnsureSharedState(const minimal::plugins::PluginRegistrationContext& context) {
    if (!SharedSettings()) {
        // core.secrets is core-provided before any plugin loads.
        SharedSecrets() = context.services != nullptr
                              ? static_cast<const minimal::config::SecretResolver*>(
                                    context.services->Find(minimal::config::kSecretsServiceName))
                              : nullptr;
        SharedSettings() = std::make_shared<minimal::cost_tracker::CostSettings>(
            minimal::cost_tracker::ParseCostSettings(context.config, SharedSecrets()));
    }
    if (!SharedRates()) {
        minimal::cost_tracker::RateSources sources;
        sources.bundled_models = LoadBundledRates();
        sources.config_rates = SharedSettings()->rates;
        sources.fetched_sources = SharedSettings()->FetchedTiers();
        SharedRates() = std::make_shared<minimal::cost_tracker::RateTable>(
            std::move(sources), context.storage);
        // Pick up a snapshot fetched by an earlier process run.
        SharedRates()->RefreshFetched();
    }
    if (!SharedStore()) {
        SharedStore() = std::make_shared<minimal::cost_tracker::CostStore>(context.storage);
    }
    if (!SharedInFlight()) SharedInFlight() = std::make_shared<minimal::cost_tracker::InFlightUsage>();
    if (!SharedStoredProjects()) {
        SharedStoredProjects() = minimal::cost_tracker::SessionDatabaseProjects(context.services);
    }
    if (!SharedGroups().available()) {
        SharedGroups() = minimal::cost_tracker::SessionSupportGroups(context.services);
    }
    if (!SharedIndex()) {
        SharedIndex() = std::make_shared<minimal::cost_tracker::SessionIndex>(*SharedStore());
    }
    if (!SharedRpc()) {
        SharedRpc() = std::make_shared<minimal::cost_tracker::CostRpcService>(
            *SharedStore(), *SharedRates(), *SharedSettings(), *SharedInFlight(), *SharedIndex(),
            minimal::cost_tracker::SpendClock::System(), SharedStoredProjects(), SharedGroups());
    }
    if (!SharedHub()) {
        SharedHub() = std::make_shared<minimal::cost_tracker::TotalsHub>(
            *SharedIndex(), [rpc = SharedRpc()](const std::string& session_id) {
                return rpc->SubtreeTotals(session_id);
            });
    }
    if (!SharedRefresher()) {
        // core.pending_tasks holds the server up while the refresh runs.
        SharedRefresher() = std::make_shared<minimal::cost_tracker::RatesRefresher>(
            *SharedSettings(), *SharedStore(), *SharedRates(), context.storage,
            context.services != nullptr
                ? static_cast<minimal::lifetime::PendingTaskService*>(
                      context.services->Find(minimal::lifetime::kPendingTaskServiceName))
                : nullptr);
    }
}

}  // namespace

MINIMAL_PLUGIN_CONFIG_SCHEMA(
    minimal::common::PluginConfigLabel(minimal::common::kPluginConfigDirName, "cost-tracker"),
    [](const nlohmann::json& config) {
        (void)minimal::cost_tracker::ParseCostSettings(config);
    })

extern "C" {

MINIMAL_PLUGIN_ABI_SYMBOLS(minimal::cost_tracker::kPluginName)

// Live: `rates` (the price table's config tier swaps under its own lock) and
// `max_session_usd` (the budget gate's atomic). The rest of CostSettings is
// held by reference elsewhere and stays as registered.
bool minimal_plugin_reconfigure(const nlohmann::json& config, std::string& error) {
    if (!SharedRates()) {
        error = "cost-tracker is not registered";
        return false;
    }
    try {
        auto settings = minimal::cost_tracker::ParseCostSettings(config, SharedSecrets());
        SharedRates()->SetConfigRates(settings.rates);
        if (SharedBudgetGate()) SharedBudgetGate()->SetMaxSessionUsd(settings.max_session_usd);
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

void minimal_plugin_register_commands(
    minimal::commands::CommandRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    EnsureSharedState(context);
    registry.Register(std::make_unique<minimal::cost_tracker::CostCommand>(
        *SharedStore(), *SharedRates(), *SharedInFlight(),
        minimal::cost_tracker::SpendClock::System(), SharedStoredProjects(), SharedIndex().get(),
        SharedGroups()));
}

void minimal_plugin_register_session_observer(
    minimal::agent::SessionObserverRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    EnsureSharedState(context);
    // The auto-refresh fires here, where the shared state is first guaranteed
    // to exist -- after the observer whose destructor joins the worker at
    // teardown is planted, so a worker (and its pending task) never runs
    // unowned.
    registry.Register(std::make_shared<minimal::cost_tracker::CostSessionObserver>(
        *SharedStore(), *SharedInFlight(), SharedIndex().get(), SharedHub().get()));
    registry.Register(std::make_shared<minimal::cost_tracker::RatesRefresherOwner>(
        *SharedRefresher()));
    registry.Register(std::make_shared<minimal::cost_tracker::TotalsHubOwner>(*SharedHub()));
    SharedRefresher()->MaybeStart();
}

// The spend ceilings (budget_gate.hpp). Registering the gate is also what lets
// a run -- or a group, for its members' runs -- pass this plugin
// `--plugin-option cost-tracker.max_usd=N` and `cost-tracker.group_max_usd=N`.
void minimal_plugin_register_round_gates(
    minimal::agent::RoundGateRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    EnsureSharedState(context);
    if (SharedBudgetGate()) return;   // one gate, whose ceiling reconfigure swaps
    SharedBudgetGate() = std::make_shared<minimal::cost_tracker::BudgetGate>(
        *SharedStore(), *SharedRates(), *SharedInFlight(), *SharedIndex(),
        SharedSettings()->max_session_usd, SharedGroups());
    registry.Register(SharedBudgetGate());
}

void minimal_plugin_register_services(
    minimal::plugins::ServiceRegistry& registry,
    const minimal::plugins::PluginRegistrationContext& context) {
    EnsureSharedState(context);

    static minimal::cost_tracker::CostTrackingServiceImpl tracking(*SharedStore(),
                                                                   *SharedRates());
    registry.Provide(minimal::cost_tracker::kCostTrackingServiceName, &tracking);

    // The PluginCall dispatch target, under the "<plugin_name>.rpc" convention
    // (see minimal/plugins/plugin_rpc.hpp).
    registry.Provide(minimal::plugins::PluginRpcServiceName(minimal::cost_tracker::kPluginName),
                     SharedRpc().get());

    // The UI data path: PluginCall (same methods as .rpc, which the dispatch
    // now reaches through here) plus the PluginSubscribe "totals" push stream.
    static minimal::cost_tracker::CostEndpoint endpoint(*SharedRpc(), *SharedHub());
    registry.Provide(
        minimal::plugins::PluginEndpointServiceName(minimal::cost_tracker::kPluginName), &endpoint);
}

// Each rate source fetched as the refresh would, without storing anything:
// it answers, the key is accepted, and the snapshot holds prices in the
// shape its format says -- each finding on that entry's url or api_key.
void minimal_plugin_check_config(const nlohmann::json& config,
                                 const minimal::plugins::ConfigCheckContext& context,
                                 nlohmann::json& out) {
    minimal::plugins::CheckReport report;
    const auto* resolver =
        context.services != nullptr
            ? static_cast<const minimal::config::SecretResolver*>(
                  context.services->Find(minimal::config::kSecretsServiceName))
            : nullptr;
    const auto settings = minimal::cost_tracker::ParseCostSettings(config, resolver);
    for (std::size_t i = 0; i < settings.rate_sources.size(); ++i) {
        if (context.cancelled()) break;
        // What is LEFT of the one budget: sources probed one after another
        // never take a full budget each.
        const auto timeout =
            std::min(context.remaining(), std::chrono::milliseconds(settings.rates_fetch_timeout_ms));
        const auto& source = settings.rate_sources[i];
        const std::string at = "rate_sources[" + std::to_string(i) + "].";
        // A spent budget says nothing about the URL: not an error on it (the
        // same call tools-web makes) -- and at startup, where nothing is
        // probed anyway, nothing at all.
        if (timeout <= std::chrono::milliseconds::zero()) {
            if (!context.startup) report.Warn(at + "url", "not checked: the check ran out of time");
            continue;
        }
        std::string bearer;
        if (source.api_key.configured()) {
            try {
                bearer = source.api_key.Get().value;
            } catch (const std::exception& error) {
                report.Fail(at + "api_key", error.what());
                continue;
            }
        }
        // The startup report probes nothing: the refresh fetches it anyway.
        if (context.startup) continue;
        const auto probe = minimal::plugins::ProbeHttp(
            source.url, bearer.empty() ? "" : "Bearer " + bearer, timeout, context.cancelled);
        if (!probe.ok) {
            report.Fail(at + (probe.status == 401 || probe.status == 403 ? "api_key" : "url"),   // NOLINT(readability-magic-numbers): HTTP status codes
                        probe.problem);
            continue;
        }
        const auto rates = minimal::cost_tracker::IngestPrices(source.format, probe.body);
        if (rates.empty()) {
            report.Fail(at + "url", std::string("answered, but holds no prices in the ") +
                                        minimal::cost_tracker::RateFormatName(source.format) +
                                        " shape -- another format?");
        } else {
            report.Ok(at + "url", std::to_string(rates.size()) + " models priced");
        }
    }
    if (settings.rate_sources.empty()) report.Ok("rate_sources", "nothing to fetch");
    out = report.rows();
}

}  // extern "C"
