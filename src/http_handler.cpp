#include "http_handler.h"

#include <Poco/URI.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <thread>

#include "logger.h"
#include "request_id_builder.h"

namespace {

constexpr int kFirstQueueNumber = 1;
constexpr int kFirstMathCoreIndex = 1;
constexpr auto kSettingsSnapshotRequestTimeout = std::chrono::seconds(5);
constexpr auto kSettingsSnapshotRetryInterval = std::chrono::seconds(1);
constexpr auto kRequestCompletionPollInterval = std::chrono::milliseconds(500);
constexpr auto kNoWait = std::chrono::milliseconds::zero();
constexpr auto kExternalStateRequestClassificationDelay = std::chrono::seconds(3);
std::filesystem::path g_settings_path;

struct ExternalStateRequestSample {
    std::chrono::steady_clock::time_point time;
    std::string uri;
};

struct ExternalStateRequestTracker {
    std::vector<ExternalStateRequestSample> samples;
    bool periodic = false;
    std::chrono::milliseconds interval{0};
    std::chrono::steady_clock::time_point last_request;
};

std::mutex g_external_state_requests_mutex;
std::unordered_map<int, ExternalStateRequestTracker> g_external_state_requests;
std::unordered_map<std::string, std::string> g_internal_state_polls;

bool IntervalsAreRegular(std::chrono::milliseconds first, std::chrono::milliseconds second) {
    const auto difference = first > second ? first - second : second - first;
    const auto tolerance = std::max(std::chrono::milliseconds(250), std::max(first, second) / 4);
    return difference <= tolerance;
}

void LogExternalStateRequestAsIs(const ExternalStateRequestSample& sample) {
    logger::log() << "HTTP request " << sample.uri << std::endl;
}

void ObserveExternalStateRequest(const std::string& uri, int query) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(g_external_state_requests_mutex);
    auto& tracker = g_external_state_requests[query];

    if (tracker.periodic) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - tracker.last_request);
        const auto tolerance = std::max(std::chrono::milliseconds(250), tracker.interval / 2);
        if (elapsed + tolerance >= tracker.interval && elapsed <= tracker.interval + tolerance) {
            tracker.interval = (tracker.interval + elapsed) / 2;
            tracker.last_request = now;
            return;
        }
        logger::log() << "Stopped periodic external /state requests for query " << query << std::endl;
        tracker = ExternalStateRequestTracker{};
    }

    tracker.samples.push_back({now, uri});
    tracker.last_request = now;
    if (tracker.samples.size() < 3) return;

    const auto first_interval =
        std::chrono::duration_cast<std::chrono::milliseconds>(tracker.samples[1].time - tracker.samples[0].time);
    const auto second_interval =
        std::chrono::duration_cast<std::chrono::milliseconds>(tracker.samples[2].time - tracker.samples[1].time);
    if (IntervalsAreRegular(first_interval, second_interval)) {
        tracker.periodic = true;
        tracker.interval = (first_interval + second_interval) / 2;
        tracker.samples.clear();
        logger::log() << "Started periodic external /state requests for query " << query << " (interval about "
                      << tracker.interval.count() << " ms)" << std::endl;
        return;
    }

    for (const auto& sample : tracker.samples) LogExternalStateRequestAsIs(sample);
    g_external_state_requests.erase(query);
}

void FlushInactiveExternalStateRequestLogs(bool force = false) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(g_external_state_requests_mutex);
    for (auto it = g_external_state_requests.begin(); it != g_external_state_requests.end();) {
        auto& tracker = it->second;
        auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(kExternalStateRequestClassificationDelay);
        if (tracker.periodic) {
            timeout = std::max(timeout, tracker.interval * 5 / 2);
        } else if (tracker.samples.size() >= 2) {
            const auto observed_interval = std::chrono::duration_cast<std::chrono::milliseconds>(
                tracker.samples.back().time - tracker.samples[tracker.samples.size() - 2].time);
            timeout = std::max(timeout, observed_interval * 5 / 2);
        }
        if (!force && now - tracker.last_request <= timeout) {
            ++it;
            continue;
        }
        if (tracker.periodic) {
            logger::log() << "Stopped periodic external /state requests for query " << it->first << std::endl;
        } else {
            for (const auto& sample : tracker.samples) LogExternalStateRequestAsIs(sample);
        }
        it = g_external_state_requests.erase(it);
    }
}

void TrySetPromise(const std::shared_ptr<std::promise<nlohmann::json>>& promise, const nlohmann::json& value) {
    try {
        promise->set_value(value);
    } catch (...) {}
}

bool IsTerminalState(const std::string& state) {
    return state == "finished" || state == "cancelled" || state == "failed";
}

bool IsTaskInQueue(const std::string& state) {
    return !IsTerminalState(state) && state != "mathcore unavailable/restarted" && state.rfind("not found on ", 0) != 0;
}

bool IsOnlineMathCore(const InstanceInfo& instance) {
    return instance.state != "unavailable" && instance.state != "registering" &&
           instance.last_heartbeat_epoch_ms > kUnsetEpochTime;
}

std::optional<bool> AllowsFutureJobs(const MathCoreSettingsCache& cache) {
    const auto setting = cache.values.find("allow_future_jobs");
    if (setting == cache.values.end()) {
        if (cache.loaded) return true;  // Older MathCores always accepted future jobs.
        return std::nullopt;
    }
    if (*setting == "false" || *setting == false) return false;
    if (*setting == "true" || *setting == true) return true;
    return std::nullopt;
}

nlohmann::json ReadCachedMathCoreSettings(const InstanceInfo& instance) {
    if (instance.state == "unavailable") return {{"error", "MathCore unavailable"}};
    if (!instance.settings_cache.loaded && instance.settings_cache.values.empty()) {
        return {{"error", "MathCore settings are being collected"}};
    }
    return instance.settings_cache.values;
}

std::string ExtractProcessingProgress(const nlohmann::json& cached_state) {
    std::string description;
    if (cached_state.contains("state") && cached_state["state"].is_object()) {
        description = cached_state["state"].value("desc", "");
    }
    if (description.empty() && cached_state.contains("desc") && cached_state["desc"].is_string()) {
        description = cached_state["desc"].get<std::string>();
    }
    if (description.empty() && cached_state.contains("message") && cached_state["message"].is_string()) {
        description = cached_state["message"].get<std::string>();
    }

    const size_t processing = description.find("Processing");
    if (processing == std::string::npos) return "";
    const size_t percent = description.find('%', processing);
    if (percent == std::string::npos) return "";
    return description.substr(processing, percent - processing + 1);
}

nlohmann::json NormalizeStateResponse(nlohmann::json payload, int query) {
    static constexpr std::array<const char*, 6> state_fields = {
        "query", "globalID", "status", "desc", "solnumbs", "time"};

    if (!payload.is_object()) payload = {{"data", std::move(payload)}};

    const bool has_state = payload.contains("state") && payload["state"].is_object();
    const bool is_flat_state = std::any_of(
        state_fields.begin(), state_fields.end(), [&](const char* field) { return payload.contains(field); });

    if (!has_state) {
        nlohmann::json state = {{"query", query},
                                {"globalID", "null"},
                                {"status", static_cast<int>(Status::Ok)},
                                {"desc", payload.value("error", "OK")},
                                {"solnumbs", 0},
                                {"time", 0}};
        if (is_flat_state) {
            for (const char* field : state_fields) {
                if (payload.contains(field)) {
                    state[field] = std::move(payload[field]);
                    payload.erase(field);
                }
            }
        } else if (payload.contains("error")) {
            state["status"] = static_cast<int>(Status::Error);
        }
        payload["state"] = std::move(state);
    } else {
        for (const char* field : state_fields) {
            if (payload.contains(field)) {
                payload["state"][field] = std::move(payload[field]);
                payload.erase(field);
            }
        }
        nlohmann::json& state = payload["state"];
        if (!state.contains("globalID")) state["globalID"] = "null";
        if (!state.contains("status")) state["status"] = static_cast<int>(Status::Ok);
        if (!state.contains("desc")) state["desc"] = "OK";
        if (!state.contains("solnumbs")) state["solnumbs"] = 0;
        if (!state.contains("time")) state["time"] = 0;
    }

    payload["state"]["query"] = query;
    if (!payload.contains("solutions") || !payload["solutions"].is_array()) {
        payload["solutions"] = nlohmann::json::array();
    }
    return payload;
}

std::string Lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

}  // namespace

inline std::string ToString(Status s) {
    switch (s) {
        case Status::Error: return "Error";
        case Status::Ok: return "Ok";
        default: return "Undefined";
    }
}

AppSettings FileRequestHandler::settings_;
std::mutex FileRequestHandler::state_mutex_;
bool FileRequestHandler::queue_state_loaded_ = false;
bool FileRequestHandler::assignment_grace_dispatch_scheduled_ = false;
bool FileRequestHandler::health_monitor_scheduled_ = false;
bool FileRequestHandler::state_poll_scheduled_ = false;
const std::string FileRequestHandler::kQueueStateFilePath = "queue_state.json";
const std::chrono::system_clock::time_point FileRequestHandler::application_start_time_ =
    std::chrono::system_clock::now();
std::chrono::steady_clock::time_point FileRequestHandler::assignment_enabled_at_ = std::chrono::steady_clock::now();
std::chrono::steady_clock::time_point FileRequestHandler::startup_recovery_deadline_ = std::chrono::steady_clock::now();
std::unordered_map<int, QueueEntry> FileRequestHandler::queue_entries_;
std::unordered_map<std::string, int> FileRequestHandler::task_queue_numbers_;
std::unordered_map<std::string, InstanceInfo> FileRequestHandler::instances_;
std::uint64_t FileRequestHandler::mathcore_settings_request_generation_ = 0;
std::vector<LogEntry> FileRequestHandler::logs_index_;
bool FileRequestHandler::subscriptions_active_ = false;
std::atomic<bool> FileRequestHandler::stopping_{false};
std::mutex FileRequestHandler::workers_mutex_;
std::condition_variable FileRequestHandler::workers_cv_;
std::vector<std::thread> FileRequestHandler::workers_;

void FileRequestHandler::Configure(const AppSettings& settings) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    settings_ = settings;
    stopping_.store(false, std::memory_order_release);
    assignment_enabled_at_ = std::chrono::steady_clock::now() + settings_.mathcore_assignment_grace;
    startup_recovery_deadline_ = std::chrono::steady_clock::now() +
                                 std::max(settings_.mathcore_assignment_grace, settings_.mathcore_instance_ttl) +
                                 settings_.mathcore_health_check_interval;
}

void FileRequestHandler::UpdateSettings(const AppSettings& settings) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    settings_ = settings;
    workers_cv_.notify_all();
}

bool FileRequestHandler::StartBackgroundWorker(std::function<void()> worker) {
    std::lock_guard<std::mutex> lock(workers_mutex_);
    if (stopping_.load(std::memory_order_acquire)) {
        return false;
    }
    workers_.emplace_back([worker = std::move(worker)]() { worker(); });
    return true;
}

void FileRequestHandler::ShutdownBackgroundWorkers() {
    stopping_.store(true, std::memory_order_release);
    workers_cv_.notify_all();

    std::vector<std::thread> workers;
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        workers.swap(workers_);
    }
    for (auto& worker : workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    FlushInactiveExternalStateRequestLogs(true);
    for (const auto& [task_id, instance_id] : g_internal_state_polls) {
        logger::log() << "Stopped /state polling for task " << task_id << " on " << instance_id << std::endl;
    }
    g_internal_state_polls.clear();
}

std::int64_t FileRequestHandler::NowEpochMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::int64_t FileRequestHandler::NowEpochSeconds() { return NowEpochMilliseconds() / 1000; }

std::string FileRequestHandler::FormatSystemTime(const std::chrono::system_clock::time_point& time_point) {
    auto time_t_value = std::chrono::system_clock::to_time_t(time_point);
    std::tm timeinfo{};
#if defined(_WIN32)
    localtime_s(&timeinfo, &time_t_value);
#else
    localtime_r(&time_t_value, &timeinfo);
#endif

    std::ostringstream oss;
    oss << std::put_time(&timeinfo, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

std::string FileRequestHandler::FormatEpochSeconds(std::int64_t epoch_seconds) {
    if (epoch_seconds <= kUnsetEpochTime) {
        return "";
    }
    return FormatSystemTime(std::chrono::system_clock::from_time_t(static_cast<std::time_t>(epoch_seconds)));
}

std::string FileRequestHandler::GenerateRequestId() {
    static std::atomic<std::uint64_t> counter{0};
    std::random_device rd;
    std::uniform_int_distribution<int> dist(100000, 999999);
    return "req_" + std::to_string(NowEpochMilliseconds()) + "_" + std::to_string(counter.fetch_add(1)) + "_" +
           std::to_string(dist(rd));
}

std::string FileRequestHandler::ExtractID(const std::string& subject) {
    const size_t last_dot = subject.find_last_of('.');
    if (last_dot == std::string::npos || last_dot + 1 >= subject.size()) {
        return "";
    }
    return subject.substr(last_dot + 1);
}

std::string FileRequestHandler::StripInstancePrefix(const std::string& id, std::string& instance_id) {
    const size_t sep = id.find("::");
    if (sep == std::string::npos) {
        return id;
    }
    instance_id = id.substr(0, sep);
    return id.substr(sep + 2);
}

nlohmann::json FileRequestHandler::GenerateResponse(int query,
                                                    const std::string& id,
                                                    Status status,
                                                    const std::string& desc) {
    nlohmann::json response;
    response["query"] = query;
    response["globalID"] = id;
    response["status"] = status;
    response["desc"] = desc;
    response["solnumbs"] = 0;
    response["time"] = 0;
    return response;
}

nlohmann::json FileRequestHandler::GenerateErrorResponse(int query, const std::string& desc) {
    return GenerateResponse(query, "null", Status::Error, desc);
}

void FileRequestHandler::LoadQueueStateLocked() {
    if (queue_state_loaded_) {
        return;
    }
    queue_state_loaded_ = true;

    std::ifstream input(kQueueStateFilePath);
    if (!input.is_open()) {
        return;
    }

    try {
        nlohmann::json json;
        input >> json;
        const std::int64_t now = NowEpochMilliseconds();
        const std::int64_t timeout_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(settings_.queue_entry_timeout).count();
        for (const auto& entry_json : json.value("entries", nlohmann::json::array())) {
            QueueEntry entry;
            entry.queue_number = entry_json.value("queue_number", 0);
            entry.task_id = entry_json.value("task_id", "");
            entry.payload = entry_json.value("payload", nlohmann::json::object());
            entry.created_epoch_ms = entry_json.value("created_epoch_ms", kUnsetEpochTime);
            entry.last_interaction_epoch_ms = entry_json.value(
                "last_interaction_epoch_ms", entry_json.value("updated_epoch_ms", entry.created_epoch_ms));
            entry.assigned_epoch_ms = entry_json.value("assigned_epoch_ms", kUnsetEpochTime);
            entry.instance_id = entry_json.value("instance_id", "");
            entry.state = entry_json.value("state", "pending");
            entry.left_queue_epoch_ms = entry_json.value("left_queue_epoch_ms", kUnsetEpochTime);
            entry.cached_state = entry_json.value("cached_state", nlohmann::json::object());
            entry.final_state_collected = entry_json.value("final_state_collected", false);
            const bool active = IsTaskInQueue(entry.state);
            entry.restored_after_connector_restart = active;
            if (!active && entry.left_queue_epoch_ms <= kUnsetEpochTime) entry.left_queue_epoch_ms = now;
            if (entry.queue_number > 0 && !entry.task_id.empty() &&
                (active || entry.last_interaction_epoch_ms + timeout_ms >= now)) {
                queue_entries_[entry.queue_number] = entry;
                task_queue_numbers_[entry.task_id] = entry.queue_number;
            }
        }
    } catch (const std::exception& e) {
        logger::log_error() << "Failed to load queue state: " << e.what() << std::endl;
    }
}

void FileRequestHandler::PersistQueueStateLocked() {
    nlohmann::json json;
    json["last_edit_epoch_ms"] = NowEpochMilliseconds();
    json["entries"] = nlohmann::json::array();
    for (const auto& [_, entry] : queue_entries_) {
        json["entries"].push_back({{"queue_number", entry.queue_number},
                                   {"task_id", entry.task_id},
                                   {"payload", entry.payload},
                                   {"created_epoch_ms", entry.created_epoch_ms},
                                   {"last_interaction_epoch_ms", entry.last_interaction_epoch_ms},
                                   {"assigned_epoch_ms", entry.assigned_epoch_ms},
                                   {"left_queue_epoch_ms", entry.left_queue_epoch_ms},
                                   {"instance_id", entry.instance_id},
                                   {"state", entry.state},
                                   {"cached_state", entry.cached_state},
                                   {"final_state_collected", entry.final_state_collected}});
    }

    std::ofstream output(kQueueStateFilePath, std::ios::trunc);
    if (!output.is_open()) {
        logger::log_error() << "Failed to write queue state file" << std::endl;
        return;
    }
    output << json.dump(4);
}

void FileRequestHandler::CleanupExpiredQueueEntriesLocked() {
    LoadQueueStateLocked();
    const std::int64_t now = NowEpochMilliseconds();
    const std::int64_t timeout_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(settings_.queue_entry_timeout).count();
    std::vector<int> remove_numbers;
    for (const auto& [number, entry] : queue_entries_) {
        const std::int64_t retention_start = std::max(entry.last_interaction_epoch_ms, entry.left_queue_epoch_ms);
        if (!IsTaskInQueue(entry.state) && retention_start + timeout_ms < now) {
            remove_numbers.push_back(number);
        }
    }
    for (int number : remove_numbers) {
        const std::string task_id = queue_entries_[number].task_id;
        logger::log() << "Released queue number " << number << " from task " << task_id << std::endl;
        task_queue_numbers_.erase(task_id);
        queue_entries_.erase(number);
    }
    if (!remove_numbers.empty()) {
        PersistQueueStateLocked();
    }
}

void FileRequestHandler::DiscardUnrecoverableRestoredEntriesLocked() {
    LoadQueueStateLocked();
    if (std::chrono::steady_clock::now() < startup_recovery_deadline_) return;

    const std::int64_t now = NowEpochMilliseconds();
    const std::int64_t ttl_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(settings_.mathcore_instance_ttl).count();
    const bool has_alive_instance = std::any_of(instances_.begin(), instances_.end(), [&](const auto& item) {
        const InstanceInfo& instance = item.second;
        return instance.state != "unavailable" && instance.state != "registering" &&
               instance.last_heartbeat_epoch_ms > kUnsetEpochTime && instance.last_heartbeat_epoch_ms + ttl_ms >= now;
    });

    bool changed = false;
    for (auto& [_, entry] : queue_entries_) {
        if (!entry.restored_after_connector_restart || !IsTaskInQueue(entry.state)) continue;

        if (entry.state == "pending" && entry.instance_id.empty()) {
            if (has_alive_instance) continue;
        } else {
            auto instance = instances_.find(entry.instance_id);
            const bool original_instance_owns_task =
                instance != instances_.end() && instance->second.state != "unavailable" &&
                instance->second.state != "registering" && instance->second.current_task_id == entry.task_id;
            if (original_instance_owns_task) {
                entry.restored_after_connector_restart = false;
                continue;
            }
        }

        const std::string description = entry.instance_id.empty()
                                          ? "No MathCore reconnected after connector restart"
                                          : "Assigned MathCore did not resume task after connector restart";
        entry.state = "mathcore unavailable/restarted";
        entry.left_queue_epoch_ms = now;
        entry.final_state_collected = true;
        entry.cached_state = {
            {"solutions", nlohmann::json::array()},
            {"state", GenerateResponse(entry.queue_number, entry.task_id, Status::Error, description)}};
        entry.restored_after_connector_restart = false;
        changed = true;
        logger::log() << "Discarded restored task " << entry.task_id << " from queue number " << entry.queue_number
                      << ": " << description << std::endl;
    }
    if (changed) PersistQueueStateLocked();
}

int FileRequestHandler::AllocateQueueNumberLocked() {
    CleanupExpiredQueueEntriesLocked();
    int number = kFirstQueueNumber;
    while (queue_entries_.find(number) != queue_entries_.end()) {
        ++number;
    }
    return number;
}

std::optional<QueueEntry> FileRequestHandler::FindQueueEntryByNumberLocked(int queue_number) {
    CleanupExpiredQueueEntriesLocked();
    auto it = queue_entries_.find(queue_number);
    if (it == queue_entries_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<QueueEntry> FileRequestHandler::FindQueueEntryByTaskIdLocked(const std::string& task_id) {
    CleanupExpiredQueueEntriesLocked();
    auto it_number = task_queue_numbers_.find(task_id);
    if (it_number == task_queue_numbers_.end()) {
        return std::nullopt;
    }
    auto it = queue_entries_.find(it_number->second);
    if (it == queue_entries_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void FileRequestHandler::TouchQueueEntryLocked(const std::string& task_id) {
    auto it_number = task_queue_numbers_.find(task_id);
    if (it_number == task_queue_numbers_.end()) {
        return;
    }
    auto it = queue_entries_.find(it_number->second);
    if (it == queue_entries_.end()) {
        return;
    }
    it->second.last_interaction_epoch_ms = NowEpochMilliseconds();
    PersistQueueStateLocked();
}

void FileRequestHandler::RemoveQueueEntryLocked(const std::string& task_id) {
    auto it_number = task_queue_numbers_.find(task_id);
    if (it_number == task_queue_numbers_.end()) {
        return;
    }
    const int queue_number = it_number->second;
    logger::log() << "Released queue number " << queue_number << " from task " << task_id << std::endl;
    queue_entries_.erase(queue_number);
    task_queue_numbers_.erase(it_number);
    PersistQueueStateLocked();
}

void FileRequestHandler::MarkUnavailableInstancesLocked() {
    const std::int64_t now = NowEpochMilliseconds();
    const std::int64_t ttl_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(settings_.mathcore_instance_ttl).count();
    const std::int64_t release_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(settings_.mathcore_instance_release).count();
    std::vector<std::string> release_ids;

    for (auto& [id, instance] : instances_) {
        if (instance.state != "unavailable" && instance.last_heartbeat_epoch_ms > kUnsetEpochTime &&
            instance.last_heartbeat_epoch_ms + ttl_ms < now) {
            instance.state = "unavailable";
            instance.settings_cache = {};
            instance.unavailable_since_epoch_ms = now;
            logger::log_error() << "MathCore heartbeat failed for " << id << " after "
                                << settings_.mathcore_instance_ttl.count() << " seconds" << std::endl;
            for (auto& [_, entry] : queue_entries_) {
                if (entry.instance_id == id && IsTaskInQueue(entry.state)) {
                    entry.state = "mathcore unavailable/restarted";
                    entry.left_queue_epoch_ms = now;
                }
            }
            PersistQueueStateLocked();
        }
        if (instance.state == "unavailable" && instance.unavailable_since_epoch_ms > kUnsetEpochTime &&
            instance.unavailable_since_epoch_ms + release_ms < now) {
            release_ids.push_back(id);
        }
    }

    for (const auto& id : release_ids) {
        logger::log() << "Released MathCore instance " << id << " after " << settings_.mathcore_instance_release.count()
                      << " seconds unavailable" << std::endl;
        instances_.erase(id);
        logs_index_.erase(
            std::remove_if(
                logs_index_.begin(), logs_index_.end(), [&](const LogEntry& entry) { return entry.instance_id == id; }),
            logs_index_.end());
    }
}

void FileRequestHandler::DispatchPendingLocked(NatsManager& nats_manager) {
    CleanupExpiredQueueEntriesLocked();
    MarkUnavailableInstancesLocked();

    const auto now = std::chrono::steady_clock::now();
    if (now < assignment_enabled_at_) return;

    bool has_online_instance = false;
    bool all_online_cores_disabled = true;
    std::vector<std::string> idle_ids;
    for (const auto& [id, instance] : instances_) {
        if (!subscriptions_active_ || !IsOnlineMathCore(instance)) continue;
        has_online_instance = true;
        const auto allows_future_jobs = AllowsFutureJobs(instance.settings_cache);
        all_online_cores_disabled = all_online_cores_disabled && allows_future_jobs == false;
        if (instance.state == "idle" && allows_future_jobs == true) {
            idle_ids.push_back(id);
        }
    }
    std::sort(idle_ids.begin(), idle_ids.end());

    std::vector<int> pending_numbers;
    for (const auto& [number, entry] : queue_entries_) {
        if (entry.state == "pending" && entry.instance_id.empty()) {
            pending_numbers.push_back(number);
        }
    }
    std::sort(pending_numbers.begin(), pending_numbers.end(), [](int lhs, int rhs) {
        const QueueEntry& left = queue_entries_.at(lhs);
        const QueueEntry& right = queue_entries_.at(rhs);
        if (left.created_epoch_ms != right.created_epoch_ms) {
            return left.created_epoch_ms < right.created_epoch_ms;
        }
        return left.queue_number < right.queue_number;
    });

    bool changed = false;
    auto idle = idle_ids.begin();
    for (int number : pending_numbers) {
        if (idle == idle_ids.end()) break;

        QueueEntry& entry = queue_entries_.at(number);
        PublishResult result;
        const std::string* instance_id;
        do {
            instance_id = &*idle++;
            const std::string subject = "MathCore." + *instance_id + ".Start." + entry.task_id;
            result = nats_manager.PublishWithResponderCheck(subject, entry.payload);
        } while (result == PublishResult::NoResponders && idle != idle_ids.end());

        if (result == PublishResult::NoResponders) break;
        if (result == PublishResult::Failed) {
            logger::log_error() << "Failed to dispatch oldest pending task " << entry.task_id
                                << "; preserving FIFO order" << std::endl;
            break;
        }

        entry.instance_id = *instance_id;
        entry.state = "assigned";
        entry.restored_after_connector_restart = false;
        entry.assignment_blocked_since.reset();
        entry.assigned_epoch_ms = NowEpochMilliseconds();
        auto& instance = instances_.at(*instance_id);
        instance.state = "busy";
        instance.current_task_id = entry.task_id;
        changed = true;
        logger::log() << "Dispatched task " << entry.task_id << " to " << *instance_id << std::endl;
    }

    const bool assignment_blocked = has_online_instance && all_online_cores_disabled;
    for (int number : pending_numbers) {
        QueueEntry& entry = queue_entries_.at(number);
        if (entry.state != "pending") continue;
        if (!assignment_blocked) {
            entry.assignment_blocked_since.reset();
            continue;
        }
        if (!entry.assignment_blocked_since) entry.assignment_blocked_since = now;
        if (now - *entry.assignment_blocked_since < settings_.queue_assignment_timeout) continue;

        entry.state = "failed";
        entry.left_queue_epoch_ms = NowEpochMilliseconds();
        entry.final_state_collected = true;
        entry.restored_after_connector_restart = false;
        entry.cached_state = {
            {"solutions", nlohmann::json::array()},
            {"state", GenerateResponse(number, entry.task_id, Status::Error, "Queue assignment timed out")}};
        changed = true;
        logger::log() << "Queue assignment timed out for task " << entry.task_id << std::endl;
    }
    if (changed) {
        PersistQueueStateLocked();
    }
}

void FileRequestHandler::PollTaskStates(NatsManager& nats_manager) {
    struct PollTarget {
        int queue_number;
        std::string task_id;
        std::string instance_id;
        std::string state;
        bool terminal;
    };
    std::vector<PollTarget> targets;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        CleanupExpiredQueueEntriesLocked();
        const std::int64_t now = NowEpochMilliseconds();
        const auto handoff_duration = std::max(settings_.mathcore_assignment_grace, settings_.mathcore_instance_ttl) +
                                      settings_.mathcore_health_check_interval;
        const std::int64_t handoff_ms = std::chrono::duration_cast<std::chrono::milliseconds>(handoff_duration).count();
        for (auto& [number, entry] : queue_entries_) {
            if (entry.instance_id.empty() || entry.state == "pending" ||
                entry.state == "mathcore unavailable/restarted") {
                continue;
            }
            if (entry.restored_after_connector_restart) {
                auto instance = instances_.find(entry.instance_id);
                const bool ownership_confirmed =
                    instance != instances_.end() && instance->second.state != "unavailable" &&
                    instance->second.state != "registering" && instance->second.current_task_id == entry.task_id;
                if (!ownership_confirmed) continue;
                entry.restored_after_connector_restart = false;
            }
            if (entry.state == "assigned") {
                auto instance = instances_.find(entry.instance_id);
                const bool ownership_confirmed = instance != instances_.end() &&
                                                 instance->second.current_task_id == entry.task_id &&
                                                 instance->second.state != "idle";
                if (!ownership_confirmed && entry.assigned_epoch_ms > kUnsetEpochTime &&
                    entry.assigned_epoch_ms + handoff_ms >= now) {
                    continue;
                }
            }
            const bool terminal = !IsTaskInQueue(entry.state);
            if (!terminal || !entry.final_state_collected) {
                targets.push_back({number, entry.task_id, entry.instance_id, entry.state, terminal});
            }
        }
    }

    std::unordered_map<std::string, std::string> active_polls;
    for (const auto& target : targets) {
        active_polls[target.task_id] = target.instance_id;
        auto existing = g_internal_state_polls.find(target.task_id);
        if (existing != g_internal_state_polls.end() && existing->second != target.instance_id) {
            logger::log() << "Stopped /state polling for task " << target.task_id << " on " << existing->second
                          << std::endl;
        }
        if (existing == g_internal_state_polls.end() || existing->second != target.instance_id) {
            logger::log() << "Started /state polling for task " << target.task_id << " on " << target.instance_id
                          << std::endl;
        }
    }
    for (const auto& [task_id, instance_id] : g_internal_state_polls) {
        if (active_polls.find(task_id) == active_polls.end()) {
            logger::log() << "Stopped /state polling for task " << task_id << " on " << instance_id << std::endl;
        }
    }
    g_internal_state_polls = std::move(active_polls);

    std::vector<std::future<nlohmann::json>> requests;
    requests.reserve(targets.size());
    for (const auto& target : targets) {
        requests.push_back(std::async(std::launch::async, [&nats_manager, target]() {
            return FileRequestHandler::RequestMathCore(
                nats_manager,
                target.instance_id,
                "State.Request." + target.task_id,
                nlohmann::json::object(),
                "State " + target.task_id,
                [target]() {
                    std::lock_guard<std::mutex> lock(FileRequestHandler::state_mutex_);
                    auto entry = FileRequestHandler::queue_entries_.find(target.queue_number);
                    if (entry == FileRequestHandler::queue_entries_.end() || entry->second.task_id != target.task_id ||
                        entry->second.instance_id != target.instance_id ||
                        entry->second.state == "mathcore unavailable/restarted") {
                        return true;
                    }
                    auto instance = FileRequestHandler::instances_.find(target.instance_id);
                    return instance == FileRequestHandler::instances_.end() || instance->second.state == "unavailable";
                });
        }));
    }

    for (size_t index = 0; index < targets.size(); ++index) {
        const auto& target = targets[index];
        nlohmann::json response = requests[index].get();
        if (response.contains("state") && response["state"].is_object()) {
            response["state"]["query"] = target.queue_number;
        }

        std::lock_guard<std::mutex> lock(state_mutex_);
        auto current = queue_entries_.find(target.queue_number);
        if (current == queue_entries_.end() || current->second.task_id != target.task_id ||
            current->second.instance_id != target.instance_id ||
            current->second.state == "mathcore unavailable/restarted") {
            continue;
        }
        if (target.state == "cancelled") {
            std::string description;
            if (response.contains("state") && response["state"].is_object()) {
                description = response["state"].value("desc", "");
            } else if (response.contains("message") && response["message"].is_string()) {
                description = response["message"].get<std::string>();
            }
            const std::string normalized_description = Lower(description);
            const bool cancellation_confirmed = normalized_description.find("cancel") != std::string::npos;
            const std::int64_t cancellation_grace_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(settings_.mathcore_cancellation_grace).count();
            const bool cancellation_grace_expired =
                current->second.left_queue_epoch_ms > kUnsetEpochTime &&
                current->second.left_queue_epoch_ms + cancellation_grace_ms <= NowEpochMilliseconds();
            if (cancellation_confirmed) {
                current->second.cached_state = std::move(response);
                current->second.final_state_collected = true;
            } else if (cancellation_grace_expired) {
                current->second.cached_state = {
                    {"solutions", nlohmann::json::array()},
                    {"state",
                     GenerateResponse(target.queue_number, target.task_id, Status::Error, "Calculation cancelled")}};
                current->second.final_state_collected = true;
            }
        } else {
            current->second.cached_state = std::move(response);
            if (target.terminal) current->second.final_state_collected = true;
        }
        PersistQueueStateLocked();
    }
}

void FileRequestHandler::OnRegisterRequest(NatsManager& nats_manager, const nlohmann::json& message) {
    const std::string boot_id = message.value("boot_id", "");
    if (boot_id.empty()) {
        logger::log_error() << "Ignoring MathCore registration without boot_id" << std::endl;
        return;
    }

    std::string assigned_id;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        MarkUnavailableInstancesLocked();
        const std::string preferred_id = message.value("preferred_id", "");
        auto preferred = instances_.find(preferred_id);
        if (!preferred_id.empty() && (preferred == instances_.end() || preferred->second.state == "unavailable")) {
            assigned_id = preferred_id;
        } else {
            for (int index = kFirstMathCoreIndex; assigned_id.empty(); ++index) {
                std::ostringstream id;
                id << "MathCore" << std::setw(2) << std::setfill('0') << index;
                if (instances_.find(id.str()) == instances_.end()) {
                    assigned_id = id.str();
                }
            }
        }

        InstanceInfo& instance = instances_[assigned_id];
        instance.instance_id = assigned_id;
        instance.boot_id = boot_id;
        // Registration assigns an ID, but MathCore may not have installed its task
        // subscriptions yet. The first heartbeat changes this to idle/busy and is
        // the readiness signal used for dispatch.
        instance.state = "registering";
        instance.settings_cache = {};
        instance.current_task_id.clear();
        instance.started_at = 0;
        instance.last_heartbeat_epoch_ms = NowEpochMilliseconds();
        instance.unavailable_since_epoch_ms = 0;
    }

    nats_manager.Publish("MathCore.Register.Response." + boot_id, {{"instance_id", assigned_id}});
    logger::log() << "Registered MathCore instance " << assigned_id << std::endl;
}

void FileRequestHandler::OnShutdown(NatsManager& nats_manager, const nlohmann::json& message) {
    const std::string instance_id = message.value("instance_id", "");
    const std::string boot_id = message.value("boot_id", "");
    if (instance_id.empty() || boot_id.empty()) {
        logger::log_error() << "Ignoring invalid MathCore shutdown notification" << std::endl;
        return;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const auto instance = instances_.find(instance_id);
        if (instance == instances_.end()) return;
        if (instance->second.boot_id != boot_id) {
            logger::log() << "Ignoring stale shutdown notification for MathCore " << instance_id << std::endl;
            return;
        }

        const std::int64_t now = NowEpochMilliseconds();
        bool queue_changed = false;
        for (auto& [_, entry] : queue_entries_) {
            if (entry.instance_id == instance_id && IsTaskInQueue(entry.state)) {
                entry.state = "mathcore unavailable/restarted";
                entry.left_queue_epoch_ms = now;
                entry.final_state_collected = true;
                queue_changed = true;
            }
        }
        if (queue_changed) PersistQueueStateLocked();

        instances_.erase(instance);
        logs_index_.erase(std::remove_if(logs_index_.begin(),
                                         logs_index_.end(),
                                         [&](const LogEntry& entry) { return entry.instance_id == instance_id; }),
                          logs_index_.end());
        DispatchPendingLocked(nats_manager);
    }
    logger::log() << "Released MathCore instance " << instance_id << " after graceful shutdown" << std::endl;
}

void FileRequestHandler::OnHeartbeat(NatsManager& nats_manager, const nlohmann::json& message) {
    const std::string instance_id = message.value("instance_id", "");
    if (instance_id.empty()) {
        return;
    }

    bool recovered = false;
    bool orphaned_task = false;
    std::uint64_t settings_generation = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto existing = instances_.find(instance_id);
        recovered = existing == instances_.end() || existing->second.state == "unavailable" ||
                    existing->second.state == "registering";
        const std::int64_t previous_started_at = existing == instances_.end() ? 0 : existing->second.started_at;
        const std::int64_t reported_started_at = message.value("started_at", kUnsetEpochTime);

        InstanceInfo& instance = instances_[instance_id];
        const auto boot_id = message.find("boot_id");
        const bool boot_changed = boot_id != message.end() && boot_id->is_string() && !instance.boot_id.empty() &&
                                *boot_id != instance.boot_id;
        const bool restarted =
            boot_changed || (previous_started_at > kUnsetEpochTime && reported_started_at > kUnsetEpochTime &&
                             previous_started_at != reported_started_at);
        instance.instance_id = instance_id;
        if (boot_id != message.end() && boot_id->is_string()) {
            instance.boot_id = boot_id->get<std::string>();
        }
        instance.state = message.value("state", "idle");
        instance.current_task_id = message.contains("current_task_id") && !message["current_task_id"].is_null()
                                     ? message["current_task_id"].get<std::string>()
                                     : "";
        instance.started_at = reported_started_at;
        const std::int64_t now = NowEpochMilliseconds();
        instance.last_heartbeat_epoch_ms = now;
        instance.unavailable_since_epoch_ms = 0;
        instance.version = message.value("version", "");
        instance.commit = message.value("commit", "");
        if (restarted) instance.settings_cache = {};
        if (subscriptions_active_ && !instance.settings_cache.loaded && !instance.settings_cache.request_generation) {
            settings_generation = ++mathcore_settings_request_generation_;
            instance.settings_cache.request_generation = settings_generation;
        }

        const auto assignment_grace_duration =
            std::max(settings_.mathcore_assignment_grace, settings_.mathcore_instance_ttl) +
            settings_.mathcore_health_check_interval;
        const std::int64_t assignment_grace_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(assignment_grace_duration).count();
        for (auto& [_, entry] : queue_entries_) {
            if (entry.instance_id != instance_id || !IsTaskInQueue(entry.state)) continue;

            const bool mathcore_owns_task = instance.state != "idle" && !instance.current_task_id.empty() &&
                                            instance.current_task_id == entry.task_id;
            if (mathcore_owns_task) entry.restored_after_connector_restart = false;
            const bool assignment_grace_elapsed = entry.state != "assigned" ||
                                                  entry.assigned_epoch_ms <= kUnsetEpochTime ||
                                                  entry.assigned_epoch_ms + assignment_grace_ms < now;
            if (restarted || (!mathcore_owns_task && assignment_grace_elapsed)) {
                entry.state = "mathcore unavailable/restarted";
                entry.left_queue_epoch_ms = now;
                entry.final_state_collected = true;
                orphaned_task = true;
                logger::log_error() << "MathCore " << instance_id << " no longer owns task " << entry.task_id
                                    << "; marking queue entry unavailable/restarted" << std::endl;
            } else if (!assignment_grace_elapsed && instance.state == "idle") {
                // An idle heartbeat can arrive before the worker reports a newly dispatched job.
                instance.state = "busy";
                instance.current_task_id.clear();
            }
        }
        if (orphaned_task) PersistQueueStateLocked();
    }

    if (settings_generation) {
        StartBackgroundWorker([&nats_manager, instance_id, settings_generation]() {
            RefreshMathCoreSettings(nats_manager, instance_id, settings_generation);
        });
    }

    if (!recovered && !orphaned_task && !settings_generation) {
        return;
    }

    if (recovered) {
        logger::log() << "Recovered MathCore instance " << instance_id << " from heartbeat" << std::endl;
        StartBackgroundWorker(
            [&nats_manager, instance_id]() { FileRequestHandler::RefreshLogsList(nats_manager, instance_id); });
    }
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        DispatchPendingLocked(nats_manager);
    }
}

void FileRequestHandler::OnSettingsUpdated(NatsManager& nats_manager,
                                           const std::string& subject,
                                           const nlohmann::json& message) {
    if (!message.is_object() || message.empty()) return;
    const auto instance_start = subject.find('.') + 1;
    const auto instance_end = subject.find('.', instance_start);
    const std::string instance_id = subject.substr(instance_start, instance_end - instance_start);

    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto instance = instances_.find(instance_id);
    if (!subscriptions_active_ || instance == instances_.end() || instance->second.state == "unavailable") return;

    instance->second.settings_cache.values.update(message);
    DispatchPendingLocked(nats_manager);
}

void FileRequestHandler::RefreshMathCoreSettings(NatsManager& nats_manager,
                                                 const std::string& instance_id,
                                                 std::uint64_t generation) {
    const auto request_obsolete = [&]() {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const auto instance = instances_.find(instance_id);
        return instance == instances_.end() || instance->second.settings_cache.request_generation != generation;
    };
    while (!stopping_.load(std::memory_order_acquire) && !request_obsolete()) {
        auto response = RequestMathCore(nats_manager,
                                        instance_id,
                                        "ViewSettings.Request",
                                        nlohmann::json::object(),
                                        "ViewSettings " + instance_id,
                                        request_obsolete,
                                        kSettingsSnapshotRequestTimeout);
        if (response.is_object() && !response.contains("error")) {
            std::lock_guard<std::mutex> lock(state_mutex_);
            const auto instance = instances_.find(instance_id);
            if (instance == instances_.end() || instance->second.settings_cache.request_generation != generation)
                return;

            auto& cache = instance->second.settings_cache;
            // Updates received during the initial fetch take precedence over the snapshot.
            response.update(cache.values);
            cache.values = std::move(response);
            cache.loaded = true;
            cache.request_generation = 0;
            DispatchPendingLocked(nats_manager);
            return;
        }

        std::unique_lock<std::mutex> lock(workers_mutex_);
        workers_cv_.wait_for(
            lock, kSettingsSnapshotRetryInterval, []() { return stopping_.load(std::memory_order_acquire); });
    }
}

void FileRequestHandler::OnTaskEvent(NatsManager& nats_manager,
                                     const std::string& subject,
                                     const nlohmann::json& message) {
    const std::string task_id = message.value("task_id", "");
    const std::string instance_id = message.value("instance_id", "");
    const std::string event = ExtractID(subject);
    if (task_id.empty() || instance_id.empty()) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto entry = FindQueueEntryByTaskIdLocked(task_id);
        if (entry.has_value()) {
            QueueEntry& stored = queue_entries_[entry->queue_number];
            stored.instance_id = instance_id;
            const bool was_in_queue = IsTaskInQueue(stored.state);
            stored.state = Lower(event);
            if (!IsTaskInQueue(stored.state)) {
                if (was_in_queue) stored.left_queue_epoch_ms = NowEpochMilliseconds();
                stored.final_state_collected = false;
            }
            PersistQueueStateLocked();
        }

        auto& instance = instances_[instance_id];
        instance.instance_id = instance_id;
        instance.last_heartbeat_epoch_ms = NowEpochMilliseconds();
        if (event == "Started") {
            instance.state = "busy";
            instance.current_task_id = task_id;
        } else if (event == "Finished" || event == "Cancelled" || event == "Failed") {
            instance.state = "idle";
            instance.current_task_id.clear();
        }
        DispatchPendingLocked(nats_manager);
    }
}

void FileRequestHandler::OnLogsUpdated(const nlohmann::json& message) {
    const std::string instance_id = message.value("instance_id", "");
    const std::string action = message.value("action", "");
    if (instance_id.empty() || !message.contains("files") || !message["files"].is_array()) {
        return;
    }

    std::lock_guard<std::mutex> lock(state_mutex_);
    for (const auto& file : message["files"]) {
        const std::string name = file.value("name", "");
        if (name.empty()) {
            continue;
        }
        if (action == "created") {
            logs_index_.erase(std::remove_if(logs_index_.begin(),
                                             logs_index_.end(),
                                             [&](const LogEntry& entry) {
                                                 return entry.instance_id == instance_id && entry.name == name;
                                             }),
                              logs_index_.end());
            logs_index_.push_back(LogEntry{instance_id, name, file.value("modified_time", kUnsetEpochTime)});
        } else if (action == "updated") {
            auto it = std::find_if(logs_index_.begin(), logs_index_.end(), [&](const LogEntry& entry) {
                return entry.instance_id == instance_id && entry.name == name;
            });
            if (it != logs_index_.end()) {
                it->modified_time = file.value("modified_time", it->modified_time);
            }
        } else if (action == "deleted") {
            logs_index_.erase(std::remove_if(logs_index_.begin(),
                                             logs_index_.end(),
                                             [&](const LogEntry& entry) {
                                                 return entry.instance_id == instance_id && entry.name == name;
                                             }),
                              logs_index_.end());
        }
    }
}

void FileRequestHandler::RefreshLogsList(NatsManager& nats_manager, const std::string& instance_id) {
    nlohmann::json response = RequestMathCore(
        nats_manager, instance_id, "LogsList.Request", nlohmann::json::object(), "LogsList " + instance_id);
    if (!response.contains("files") || !response["files"].is_array()) {
        return;
    }

    std::lock_guard<std::mutex> lock(state_mutex_);
    const auto instance = instances_.find(instance_id);
    if (instance == instances_.end()) {
        logger::log() << "Ignoring LogsList response for released instance " << instance_id << std::endl;
        return;
    }
    logs_index_.erase(std::remove_if(logs_index_.begin(),
                                     logs_index_.end(),
                                     [&](const LogEntry& entry) { return entry.instance_id == instance_id; }),
                      logs_index_.end());
    for (const auto& file : response["files"]) {
        if (file.is_string()) {
            logs_index_.push_back(LogEntry{instance_id, file.get<std::string>(), 0});
        } else {
            logs_index_.push_back(
                LogEntry{instance_id, file.value("name", ""), file.value("modified_time", kUnsetEpochTime)});
        }
    }
}

nlohmann::json FileRequestHandler::RequestMathCore(NatsManager& nats_manager,
                                                   const std::string& instance_id,
                                                   const std::string& subject_suffix,
                                                   nlohmann::json payload,
                                                   const std::string& request_name,
                                                   std::function<bool()> cancel_requested,
                                                   std::chrono::seconds timeout) {
    const std::string request_id = GenerateRequestId();
    const std::string response_subject = "MathCore.Response." + request_id;
    payload["request_id"] = request_id;

    auto promise = std::make_shared<std::promise<nlohmann::json>>();
    auto future = promise->get_future();
    auto done = std::make_shared<std::atomic<bool>>(false);

    if (!nats_manager.Subscribe(response_subject, [promise, done](const std::string&, const nlohmann::json& message) {
            if (done->exchange(true)) {
                return;
            }
            TrySetPromise(promise, message);
        })) {
        return {{"error", "Failed to subscribe to response subject"}};
    }

    const std::string subject = "MathCore." + instance_id + "." + subject_suffix;
    if (!nats_manager.Publish(subject, payload)) {
        nats_manager.Unsubscribe(response_subject);
        return {{"error", "Failed to publish MathCore request"}};
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!stopping_.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        if (cancel_requested && cancel_requested()) {
            done->store(true);
            nats_manager.Unsubscribe(response_subject);
            return {{"error", "Request cancelled because task or MathCore is no longer active"}};
        }
        if (future.wait_until(std::min(deadline, std::chrono::steady_clock::now() + kRequestCompletionPollInterval)) ==
            std::future_status::ready) {
            nlohmann::json response = future.get();
            nats_manager.Unsubscribe(response_subject);
            return response;
        }
    }

    if (stopping_.load(std::memory_order_acquire)) {
        nats_manager.Unsubscribe(response_subject);
        return {{"error", "Application shutting down"}};
    }

    if (future.wait_for(kNoWait) != std::future_status::ready) {
        nats_manager.Unsubscribe(response_subject);
        logger::log_error() << "Timeout waiting for " << request_name << std::endl;
        return {{"error", "MathCore timeout reached"}};
    }

    nlohmann::json response = future.get();
    nats_manager.Unsubscribe(response_subject);
    return response;
}

std::string FileRequestHandler::GetQueryParam(const std::string& uri, const std::string& key) {
    try {
        Poco::URI parsed(uri);
        for (const auto& param : parsed.getQueryParameters()) {
            if (param.first == key) {
                return param.second;
            }
        }
    } catch (const std::exception& e) {
        logger::log_error() << "Failed to parse URI parameter " << key << ": " << e.what() << std::endl;
    }
    return "";
}

int FileRequestHandler::ParseQueryNumber(const std::string& uri) {
    for (const std::string& key : {"queue", "numTicket", "num"}) {
        const std::string value = GetQueryParam(uri, key);
        if (!value.empty()) {
            try {
                return std::stoi(value);
            } catch (const std::exception&) {
                return 0;
            }
        }
    }
    return 0;
}

nlohmann::json FileRequestHandler::ParseLogsListOptions(const std::string& uri) {
    nlohmann::json options = {{"sort", "name"}, {"order", "desc"}};
    for (const auto& key : {"sort", "order", "instance", "instance_order"}) {
        const std::string value = GetQueryParam(uri, key);
        if (!value.empty()) {
            options[key] = value;
        }
    }
    if (options["sort"] != "name" && options["sort"] != "date") return {{"error", "invalid sort value"}};
    if (options["order"] != "asc" && options["order"] != "desc") return {{"error", "invalid order value"}};
    if (options.contains("instance_order") && options["instance_order"] != "asc" &&
        options["instance_order"] != "desc") {
        return {{"error", "invalid instance_order value"}};
    }
    return options;
}

bool FileRequestHandler::StartMathCoreSubscriptions(NatsManager& nats_manager) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (subscriptions_active_) {
        return true;
    }

    bool ok = true;
    ok = nats_manager.Subscribe("MathCore.Register.Request",
                                [&nats_manager](const std::string&, const nlohmann::json& message) {
                                    FileRequestHandler::OnRegisterRequest(nats_manager, message);
                                }) &&
         ok;
    ok = nats_manager.Subscribe("MathCore.*.Heartbeat",
                                [&nats_manager](const std::string&, const nlohmann::json& message) {
                                    FileRequestHandler::OnHeartbeat(nats_manager, message);
                                }) &&
         ok;
    ok = nats_manager.Subscribe("MathCore.*.Shutdown",
                                [&nats_manager](const std::string&, const nlohmann::json& message) {
                                    FileRequestHandler::OnShutdown(nats_manager, message);
                                }) &&
         ok;
    ok = nats_manager.Subscribe("MathCore.*.Task.*",
                                [&nats_manager](const std::string& subject, const nlohmann::json& message) {
                                    FileRequestHandler::OnTaskEvent(nats_manager, subject, message);
                                }) &&
         ok;
    ok = nats_manager.Subscribe("MathCore.*.Logs.Updated", [](const std::string&, const nlohmann::json& message) {
        FileRequestHandler::OnLogsUpdated(message);
    }) && ok;
    ok = nats_manager.Subscribe("MathCore.*.Settings.Updated",
                                [&nats_manager](const std::string& subject, const nlohmann::json& message) {
                                    FileRequestHandler::OnSettingsUpdated(nats_manager, subject, message);
                                }) &&
         ok;
    subscriptions_active_ = ok;
    if (ok && !health_monitor_scheduled_) {
        health_monitor_scheduled_ = true;
        StartBackgroundWorker([&nats_manager]() {
            while (!FileRequestHandler::stopping_.load(std::memory_order_acquire)) {
                std::chrono::seconds interval;
                {
                    std::lock_guard<std::mutex> state_lock(FileRequestHandler::state_mutex_);
                    interval = FileRequestHandler::settings_.mathcore_health_check_interval;
                }
                std::unique_lock<std::mutex> worker_lock(FileRequestHandler::workers_mutex_);
                FileRequestHandler::workers_cv_.wait_for(worker_lock, interval);
                const bool stopping = FileRequestHandler::stopping_.load(std::memory_order_acquire);
                worker_lock.unlock();
                if (stopping) {
                    return;
                }

                FlushInactiveExternalStateRequestLogs();
                std::lock_guard<std::mutex> state_lock(FileRequestHandler::state_mutex_);
                FileRequestHandler::DispatchPendingLocked(nats_manager);
                FileRequestHandler::DiscardUnrecoverableRestoredEntriesLocked();
            }
        });
    }
    if (ok && !state_poll_scheduled_) {
        state_poll_scheduled_ = true;
        StartBackgroundWorker([&nats_manager]() {
            while (!FileRequestHandler::stopping_.load(std::memory_order_acquire)) {
                FileRequestHandler::PollTaskStates(nats_manager);
                std::chrono::seconds interval;
                {
                    std::lock_guard<std::mutex> state_lock(FileRequestHandler::state_mutex_);
                    interval = FileRequestHandler::settings_.mathcore_state_poll_interval;
                }
                std::unique_lock<std::mutex> worker_lock(FileRequestHandler::workers_mutex_);
                FileRequestHandler::workers_cv_.wait_for(worker_lock, interval);
                const bool stopping = FileRequestHandler::stopping_.load(std::memory_order_acquire);
                if (stopping) return;
            }
        });
    }
    if (ok && !assignment_grace_dispatch_scheduled_) {
        assignment_grace_dispatch_scheduled_ = true;
        StartBackgroundWorker([&nats_manager]() {
            std::unique_lock<std::mutex> worker_lock(FileRequestHandler::workers_mutex_);
            FileRequestHandler::workers_cv_.wait_until(worker_lock, FileRequestHandler::assignment_enabled_at_, []() {
                return FileRequestHandler::stopping_.load(std::memory_order_acquire);
            });
            worker_lock.unlock();
            if (FileRequestHandler::stopping_.load(std::memory_order_acquire)) {
                return;
            }
            std::lock_guard<std::mutex> lock(FileRequestHandler::state_mutex_);
            FileRequestHandler::DispatchPendingLocked(nats_manager);
        });
    }
    return ok;
}

void FileRequestHandler::ResetMathCoreSubscriptions() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    subscriptions_active_ = false;
    for (auto& [_, instance] : instances_) instance.settings_cache = {};
    for (auto& [_, entry] : queue_entries_) entry.assignment_blocked_since.reset();
}

void FileRequestHandler::handleRequest(Poco::Net::HTTPServerRequest& request, Poco::Net::HTTPServerResponse& response) {
    response.setStatus(Poco::Net::HTTPResponse::HTTP_OK);
    response.setContentType("application/json");

    std::ostream& ostr = response.send();
    try {
        const std::string uri = request.getURI();
        if (uri.find("/state") == 0) {
            ObserveExternalStateRequest(request.getMethod() + " " + uri, ParseQueryNumber(uri));
        } else {
            logger::log() << "HTTP request " << request.getMethod() << " " << uri << std::endl;
        }
        if (uri.find("/start") == 0) {
            HandleStart(request, ostr);
        } else if (uri.find("/state") == 0) {
            HandleState(ostr, ParseQueryNumber(uri));
        } else if (uri.find("/logslist") == 0 || uri.find("/loglist") == 0) {
            nlohmann::json options = ParseLogsListOptions(uri);
            if (options.contains("error")) {
                ostr << options.dump();
            } else {
                HandleLogsList(ostr, options);
            }
        } else if (uri.find("/getlog") == 0) {
            const std::string id = GetQueryParam(uri, "id");
            if (id.empty()) {
                ostr << nlohmann::json({{"error", "invalid or missing id"}}).dump();
            } else {
                HandleGetLog(ostr, id, GetQueryParam(uri, "instance"));
            }
        } else if (uri.find("/getqueue") == 0) {
            HandleGetQueue(ostr);
        } else if (uri.find("/stopcalculation") == 0) {
            std::string id = GetQueryParam(uri, "id");
            if (id.empty()) {
                const int queue = ParseQueryNumber(uri);
                std::lock_guard<std::mutex> lock(state_mutex_);
                auto entry = FindQueueEntryByNumberLocked(queue);
                if (entry.has_value()) {
                    id = entry->task_id;
                }
            }
            if (id.empty()) {
                ostr << nlohmann::json({{"error", "invalid or missing id/queue"}}).dump();
            } else {
                HandleStopCalculation(ostr, id);
            }
        } else if (uri.find("/natslogslist") == 0 || uri.find("/natsloglist") == 0) {
            HandleNatsLogsList(ostr);
        } else if (uri.find("/natsgetlog") == 0) {
            HandleNatsGetLog(ostr, GetQueryParam(uri, "id"));
        } else if (uri.find("/changesettings") == 0) {
            HandleChangeSettings(request, ostr, GetQueryParam(uri, "id"));
        } else if (uri.find("/viewsettings") == 0) {
            HandleViewSettings(ostr, GetQueryParam(uri, "id"));
        } else {
            ostr << nlohmann::json({{"error", "unknown command"}}).dump();
        }
    } catch (const std::exception& e) {
        logger::log_error() << "Unhandled HTTP handler exception: " << e.what() << std::endl;
        ostr << nlohmann::json({{"error", "internal error"}, {"details", e.what()}}).dump();
    }
}

void FileRequestHandler::HandleChangeSettings(Poco::Net::HTTPServerRequest& request,
                                              std::ostream& ostr,
                                              const std::string& instance_id) {
    std::ostringstream body;
    body << request.stream().rdbuf();
    if (body.str().empty()) {
        ostr << nlohmann::json({{"error", "Message is empty"}}).dump();
        return;
    }

    nlohmann::json payload;
    try {
        payload = nlohmann::json::parse(body.str());
    } catch (const std::exception& e) {
        logger::log_error() << "Invalid JSON in ChangeSettings request: " << e.what() << std::endl;
        ostr << nlohmann::json({{"error", "Invalid JSON body"}}).dump();
        return;
    }

    if (!payload.is_object() || payload.empty()) {
        ostr << nlohmann::json({{"error", "Expected a non-empty object containing setting names and values"}}).dump();
        return;
    }
    for (const auto& [name, value] : payload.items()) {
        if (!value.is_string()) {
            ostr << nlohmann::json({{"error", "Setting value must be a string: " + name}}).dump();
            return;
        }
    }

    if (!instance_id.empty()) {
        nlohmann::json response = RequestMathCore(
            nats_manager_, instance_id, "ChangeSettings.Request", payload, "ChangeSettings " + instance_id);
        response["ID"] = instance_id;
        ostr << response.dump();
        return;
    }

    std::lock_guard<std::mutex> lock(state_mutex_);
    const AppSettings current = LoadAppSettings(g_settings_path.string());
    AppSettings updated = current;
    for (const auto& [name, value_json] : payload.items()) {
        const std::string value = value_json.get<std::string>();
        std::string error;
        if (!ApplyAppSetting(updated, name, value, error)) {
            ostr << nlohmann::json({{"error", error}}).dump();
            return;
        }
    }

    std::string error;
    if (!SaveAppSettings(g_settings_path.string(), updated, error)) {
        logger::log_error() << "ChangeSettings failed: " << error << std::endl;
        ostr << nlohmann::json({{"error", error}}).dump();
        return;
    }
    auto status = DescribeAppSettingsChanges(current, updated);
    if (status.empty()) {
        status.push_back("No settings were changed");
    }
    ostr << nlohmann::json({{"Status", status}}).dump();
}

void FileRequestHandler::HandleViewSettings(std::ostream& ostr, const std::string& instance_id) {
    if (!instance_id.empty()) {
        nlohmann::json response;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            const auto instance = instances_.find(instance_id);
            response = instance == instances_.end() ? nlohmann::json({{"error", "MathCore unavailable"}})
                                                    : ReadCachedMathCoreSettings(instance->second);
        }
        ostr << nlohmann::json({{"ID", instance_id}, {"Settings", response}}).dump();
        return;
    }

    nlohmann::json response = nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (const auto& [name, value] : GetAppSettingsValues(settings_)) {
            response[name] = value;
        }
    }
    ostr << response.dump();
}

void FileRequestHandler::HandleStart(Poco::Net::HTTPServerRequest& request, std::ostream& ostr) {
    std::ostringstream body;
    body << request.stream().rdbuf();
    if (body.str().empty()) {
        ostr << nlohmann::json({{"error", "Message is empty"}}).dump();
        return;
    }

    try {
        nlohmann::json message = nlohmann::json::parse(body.str());
        std::string task_id;
        int queue_number = 0;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            queue_number = AllocateQueueNumberLocked();
            const auto base_timestamp = std::chrono::system_clock::now();
            std::chrono::seconds timestamp_offset{0};
            do {
                task_id = RequestIdBuilder().Build(message, base_timestamp + timestamp_offset);
                ++timestamp_offset;
            } while (task_queue_numbers_.find(task_id) != task_queue_numbers_.end());
            const std::int64_t now = NowEpochMilliseconds();
            QueueEntry entry;
            entry.queue_number = queue_number;
            entry.task_id = task_id;
            entry.payload = message;
            entry.created_epoch_ms = now;
            entry.last_interaction_epoch_ms = now;
            entry.state = "pending";
            queue_entries_[queue_number] = std::move(entry);
            task_queue_numbers_[task_id] = queue_number;
            logger::log() << "Assigned queue number " << queue_number << " to task " << task_id << std::endl;
            PersistQueueStateLocked();
            DispatchPendingLocked(nats_manager_);
        }
        ostr << GenerateResponse(queue_number, task_id, Status::Ok, "BUFFERED").dump();
    } catch (const std::exception& e) {
        logger::log_error() << "Invalid JSON in Start request: " << e.what() << std::endl;
        ostr << GenerateErrorResponse(0, "Invalid JSON body").dump();
    }
}

void FileRequestHandler::HandleState(std::ostream& ostr, int queue_number) {
    const auto write_response = [&](nlohmann::json response) {
        ostr << NormalizeStateResponse(std::move(response), queue_number).dump();
    };
    QueueEntry entry;
    int pending_position = 0;
    std::optional<QueueEntry> first_active_entry;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto found = FindQueueEntryByNumberLocked(queue_number);
        if (!found.has_value()) {
            write_response(GenerateResponse(queue_number, "", Status::Error, "Wrong query number"));
            return;
        }
        TouchQueueEntryLocked(found->task_id);
        entry = *FindQueueEntryByNumberLocked(queue_number);

        if (entry.state == "pending") {
            std::vector<int> pending_numbers;
            for (const auto& [number, queued_entry] : queue_entries_) {
                if (queued_entry.state == "pending" && queued_entry.instance_id.empty()) {
                    pending_numbers.push_back(number);
                }
                if (!queued_entry.instance_id.empty() && queued_entry.state != "pending" &&
                    queued_entry.state != "mathcore unavailable/restarted" && !IsTerminalState(queued_entry.state) &&
                    (!first_active_entry.has_value() || number < first_active_entry->queue_number)) {
                    first_active_entry = queued_entry;
                }
            }
            std::sort(pending_numbers.begin(), pending_numbers.end());
            const auto position = std::find(pending_numbers.begin(), pending_numbers.end(), queue_number);
            if (position != pending_numbers.end()) {
                pending_position = static_cast<int>(std::distance(pending_numbers.begin(), position)) + 1;
            }
        }
    }

    if (entry.state == "pending") {
        std::string description = "Task in queue: " + std::to_string(pending_position);
        if (first_active_entry.has_value()) {
            const nlohmann::json& active_state = first_active_entry->cached_state;
            std::string progress;
            if (active_state.contains("state") && active_state["state"].is_object()) {
                progress = active_state["state"].value("desc", "");
            } else if (active_state.contains("message") && active_state["message"].is_string()) {
                progress = active_state["message"].get<std::string>();
            }
            if (!progress.empty()) {
                description += ", " + progress;
            }
        }

        nlohmann::json response;
        response["solutions"] = nlohmann::json::array();
        response["state"] = GenerateResponse(queue_number, entry.task_id, Status::Ok, description);
        write_response(std::move(response));
        return;
    }
    if (entry.state == "mathcore unavailable/restarted") {
        write_response(GenerateResponse(
            queue_number, entry.task_id, Status::Error, "MathCore instance was restarted or unavailable"));
        return;
    }

    nlohmann::json response = entry.cached_state;
    if (response.empty()) {
        nlohmann::json state;
        state["solutions"] = nlohmann::json::array();
        state["state"] = GenerateResponse(queue_number, entry.task_id, Status::Ok, "State is being collected");
        write_response(std::move(state));
        return;
    }
    if (response.contains("message") || response.contains("error")) {
        nlohmann::json state;
        state["solutions"] = nlohmann::json::array();
        state["state"] = response.contains("error")
                           ? GenerateResponse(queue_number, entry.task_id, Status::Error, response["error"])
                           : GenerateResponse(queue_number, entry.task_id, Status::Ok, response["message"]);
        write_response(std::move(state));
        return;
    }
    if (response.contains("state") && response["state"].is_object()) {
        response["state"]["query"] = queue_number;
    }
    write_response(std::move(response));
}

void FileRequestHandler::HandleLogsList(std::ostream& ostr, const nlohmann::json& options) {
    std::vector<LogEntry> logs;
    bool include_instance_prefix = true;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        MarkUnavailableInstancesLocked();
        // Keep instance-qualified log names while unavailable MathCores are retained.
        // Prefixes can be removed only after release leaves exactly one registered instance.
        include_instance_prefix = instances_.size() != 1;
        logs = logs_index_;
    }

    const std::string instance_filter = options.value("instance", "");
    if (!instance_filter.empty()) {
        logs.erase(
            std::remove_if(
                logs.begin(), logs.end(), [&](const LogEntry& entry) { return entry.instance_id != instance_filter; }),
            logs.end());
    }

    const std::string sort_by = options.value("sort", "name");
    const std::string order = options.value("order", "desc");
    const bool asc = order == "asc";
    std::sort(logs.begin(), logs.end(), [&](const LogEntry& lhs, const LogEntry& rhs) {
        if (options.contains("instance_order") && lhs.instance_id != rhs.instance_id) {
            return options["instance_order"] == "asc" ? lhs.instance_id < rhs.instance_id
                                                      : lhs.instance_id > rhs.instance_id;
        }
        if (sort_by == "date" && lhs.modified_time != rhs.modified_time) {
            return asc ? lhs.modified_time < rhs.modified_time : lhs.modified_time > rhs.modified_time;
        }
        return asc ? lhs.name < rhs.name : lhs.name > rhs.name;
    });

    nlohmann::json response;
    response["files"] = nlohmann::json::array();
    for (const auto& entry : logs) {
        response["files"].push_back(include_instance_prefix ? entry.instance_id + "::" + entry.name : entry.name);
    }
    ostr << response.dump();
}

void FileRequestHandler::HandleGetLog(std::ostream& ostr, const std::string& id, const std::string& instance_filter) {
    std::string instance_id = instance_filter;
    std::string real_id = StripInstancePrefix(id, instance_id);
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (instance_id.empty()) {
            auto task = FindQueueEntryByTaskIdLocked(real_id);
            if (task.has_value()) {
                instance_id = task->instance_id;
            }
        }
        if (instance_id.empty()) {
            auto it = std::find_if(
                logs_index_.begin(), logs_index_.end(), [&](const LogEntry& entry) { return entry.name == real_id; });
            if (it != logs_index_.end()) {
                instance_id = it->instance_id;
            }
        }
    }
    if (instance_id.empty()) {
        ostr << nlohmann::json({{"error", "Log file not found"}}).dump();
        return;
    }
    ostr << RequestMathCore(
                nats_manager_, instance_id, "GetLog.Request." + real_id, nlohmann::json::object(), "GetLog " + real_id)
                .dump();
}

void FileRequestHandler::HandleGetQueue(std::ostream& ostr) {
    nlohmann::json response;
    response["0. " + FormatSystemTime(std::chrono::system_clock::now())] = "Current time";
    response["1. " + FormatSystemTime(application_start_time_)] = "nats-connector restart time";
    response["2. Queue"] = nlohmann::json::array();
    response["3. MathCores"] = nlohmann::json::object();
    response["4. Settings"] = nlohmann::json::object();

    std::vector<std::pair<std::string, nlohmann::json>> mathcore_settings;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        CleanupExpiredQueueEntriesLocked();
        MarkUnavailableInstancesLocked();
        std::vector<int> numbers;
        for (const auto& [number, entry] : queue_entries_) {
            if (IsTaskInQueue(entry.state)) numbers.push_back(number);
        }
        if (numbers.empty()) {
            response["2. Queue"].push_back("Queue empty");
        } else {
            std::sort(numbers.begin(), numbers.end());
            for (int number : numbers) {
                const auto& entry = queue_entries_[number];
                const std::string progress = ExtractProcessingProgress(entry.cached_state);
                response["2. Queue"].push_back(std::to_string(number) + ": " + entry.task_id + ", assigned: " +
                                               (entry.instance_id.empty() ? "none" : entry.instance_id) +
                                               (progress.empty() ? ", state: " + entry.state : ", " + progress));
            }
        }

        for (const auto& [id, instance] : instances_) {
            auto cached_settings = ReadCachedMathCoreSettings(instance);
            response["3. MathCores"][id] = {
                {"1. Restart time", FormatEpochSeconds(instance.started_at)},
                {"2. allow_future_jobs", cached_settings.value("allow_future_jobs", nlohmann::json(nullptr))},
                {"3. State", instance.state},
                {"4. Current task",
                 instance.current_task_id.empty() ? nlohmann::json(nullptr) : nlohmann::json(instance.current_task_id)},
                {"5. Version", instance.version},
                {"6. Commit hash", instance.commit}};
            mathcore_settings.emplace_back(id, std::move(cached_settings));
        }

        nlohmann::json connector_settings = nlohmann::json::object();
        for (const auto& [name, value] : GetAppSettingsValues(settings_)) {
            connector_settings[name] = value;
        }
        response["4. Settings"]["1. nats-connector"] = std::move(connector_settings);
    }

    std::sort(mathcore_settings.begin(), mathcore_settings.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.first < rhs.first;
    });
    for (size_t i = 0; i < mathcore_settings.size(); ++i) {
        auto& [id, values] = mathcore_settings[i];
        response["4. Settings"][std::to_string(i + 2) + ". " + id] = std::move(values);
    }
    ostr << response.dump();
}

void FileRequestHandler::HandleStopCalculation(std::ostream& ostr, const std::string& id) {
    std::string instance_id;
    const std::string task_id = StripInstancePrefix(id, instance_id);
    QueueEntry entry;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto found = FindQueueEntryByTaskIdLocked(task_id);
        if (!found.has_value()) {
            ostr << nlohmann::json({{"id", task_id}, {"status", "Not found"}}).dump();
            return;
        }
        TouchQueueEntryLocked(task_id);
        entry = *FindQueueEntryByTaskIdLocked(task_id);
        if (!IsTaskInQueue(entry.state)) {
            ostr << nlohmann::json({{"id", task_id}, {"status", "Task is not active"}}).dump();
            return;
        }
        if (entry.state == "pending") {
            QueueEntry& stored = queue_entries_[entry.queue_number];
            stored.state = "cancelled";
            stored.left_queue_epoch_ms = NowEpochMilliseconds();
            stored.final_state_collected = true;
            stored.cached_state = {
                {"solutions", nlohmann::json::array()},
                {"state", GenerateResponse(entry.queue_number, task_id, Status::Ok, "Removed from queue")}};
            PersistQueueStateLocked();
            ostr << nlohmann::json({{"id", task_id}, {"status", "Removed from queue"}}).dump();
            return;
        }
        if (instance_id.empty()) {
            instance_id = entry.instance_id;
        }
    }

    nlohmann::json request;
    request["id"] = task_id;
    request["task_id"] = task_id;
    nlohmann::json response = RequestMathCore(
        nats_manager_, instance_id, "StopCalculation.Request." + task_id, request, "StopCalculation " + task_id);
    if (!response.contains("error")) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        auto found = FindQueueEntryByTaskIdLocked(task_id);
        if (found.has_value()) {
            QueueEntry& stored = queue_entries_[found->queue_number];
            if (response.value("status", "") == "Not found") {
                stored.state = "not found on " + instance_id;
                stored.left_queue_epoch_ms = NowEpochMilliseconds();
                stored.final_state_collected = true;
            } else if (IsTaskInQueue(stored.state)) {
                stored.state = "cancelled";
                stored.left_queue_epoch_ms = NowEpochMilliseconds();
                stored.final_state_collected = false;
            }
            PersistQueueStateLocked();
        }
    }
    ostr << response.dump();
}

void FileRequestHandler::HandleNatsLogsList(std::ostream& ostr) {
    nlohmann::json response;
    response["files"] = nlohmann::json::array();
    const std::filesystem::path logs_dir("logs/nats-connector");
    if (std::filesystem::exists(logs_dir)) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator
                 it(logs_dir, std::filesystem::directory_options::skip_permission_denied, ec),
             end;
             it != end;
             it.increment(ec)) {
            if (!ec && it->is_regular_file(ec)) {
                response["files"].push_back(it->path().stem().string());
            }
        }
    }
    ostr << response.dump();
}

void FileRequestHandler::HandleNatsGetLog(std::ostream& ostr, const std::string& id) {
    const std::filesystem::path logs_dir("logs/nats-connector");
    const std::string target = std::filesystem::path(id).stem().string();
    std::filesystem::path found;
    if (std::filesystem::exists(logs_dir)) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator
                 it(logs_dir, std::filesystem::directory_options::skip_permission_denied, ec),
             end;
             it != end;
             it.increment(ec)) {
            if (!ec && it->is_regular_file(ec) && it->path().stem().string() == target) {
                found = it->path();
                break;
            }
        }
    }
    if (found.empty()) {
        ostr << nlohmann::json({{"error", "Log file not found"}}).dump();
        return;
    }
    ostr << PackLogFileToJson(found).dump();
}

nlohmann::json FileRequestHandler::PackLogFileToJson(const std::filesystem::path& log_path) {
    nlohmann::json response;
    response["filename"] = log_path.filename().string();
    response["lines"] = nlohmann::json::array();
    std::ifstream input(log_path);
    std::string line;
    while (std::getline(input, line)) {
        response["lines"].push_back(line);
    }
    return response;
}

int ServerApp::main(const std::vector<std::string>&) {
    const std::filesystem::path settings_path =
        std::filesystem::absolute(std::filesystem::path(commandPath())).parent_path() / "settings.ini";
    g_settings_path = settings_path;
    logger::log() << "Loading settings from " << settings_path.string() << std::endl;
    AppSettings settings = LoadAppSettings(settings_path.string());
    logger::log() << "Effective settings: queue_entry_timeout_sec=" << settings.queue_entry_timeout.count()
                  << ", queue_assignment_timeout_sec=" << settings.queue_assignment_timeout.count()
                  << ", mathcore_state_poll_interval_sec=" << settings.mathcore_state_poll_interval.count()
                  << ", mathcore_cancellation_grace_sec=" << settings.mathcore_cancellation_grace.count()
                  << ", mathcore_instance_ttl_sec=" << settings.mathcore_instance_ttl.count()
                  << ", mathcore_assignment_grace_sec=" << settings.mathcore_assignment_grace.count()
                  << ", mathcore_instance_release_sec=" << settings.mathcore_instance_release.count()
                  << ", mathcore_health_check_interval_sec=" << settings.mathcore_health_check_interval.count()
                  << std::endl;
    FileRequestHandler::Configure(settings);
    int port = 9000;

    NatsManager nats_manager;
    Poco::Net::ServerSocket svs(port);
    Poco::Net::HTTPServer srv(new FileRequestHandlerFactory(nats_manager), svs, new Poco::Net::HTTPServerParams);
    srv.start();
    logger::log() << "HTTP Server started on port " << port << std::endl;
    nats_manager.StartReconnectLoop(
        settings.nats_url,
        settings.nats_reconnect_interval,
        [&]() {
            logger::log() << "Connected to NATS server" << std::endl;
            FileRequestHandler::StartMathCoreSubscriptions(nats_manager);
        },
        [&]() { FileRequestHandler::ResetMathCoreSubscriptions(); });

    std::atomic<bool> stop_settings_watcher{false};
    std::thread settings_watcher([&]() {
        auto read_file = [&]() -> std::optional<std::string> {
            std::ifstream input(settings_path, std::ios::binary);
            if (!input.is_open()) return std::nullopt;
            return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        };

        std::optional<std::string> applied_content = read_file();
        std::optional<std::string> candidate_content;
        int stable_checks = 0;
        while (!stop_settings_watcher.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            const auto current_content = read_file();
            if (!current_content || current_content == applied_content) {
                candidate_content.reset();
                stable_checks = 0;
                continue;
            }
            if (current_content != candidate_content) {
                candidate_content = current_content;
                stable_checks = 1;
                continue;
            }
            if (++stable_checks < 2) continue;

            AppSettings new_settings = LoadAppSettings(settings_path.string());
            applied_content = read_file();
            candidate_content.reset();
            stable_checks = 0;
            if (AppSettingsEqual(settings, new_settings)) continue;

            LogAppSettingsChanges(settings, new_settings);
            FileRequestHandler::UpdateSettings(new_settings);
            if (settings.nats_url != new_settings.nats_url) {
                FileRequestHandler::ResetMathCoreSubscriptions();
            }
            nats_manager.UpdateReconnectSettings(new_settings.nats_url, new_settings.nats_reconnect_interval);
            settings = new_settings;
        }
    });

    waitForTerminationRequest();
    stop_settings_watcher.store(true, std::memory_order_release);
    settings_watcher.join();
    srv.stop();
    nats_manager.StopReconnectLoop();
    FileRequestHandler::ShutdownBackgroundWorkers();
    nats_manager.Disconnect();

    return Application::EXIT_OK;
}
