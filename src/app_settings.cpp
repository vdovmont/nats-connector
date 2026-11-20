#include "app_settings.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "logger.h"

namespace {

using SerializedSettings = std::array<std::pair<const char*, std::string>, 9>;

SerializedSettings SerializeSettings(const AppSettings& settings) {
    return {{
        {"nats_url", settings.nats_url},
        {"nats_reconnect_interval_sec", std::to_string(settings.nats_reconnect_interval.count())},
        {"queue_entry_timeout_sec", std::to_string(settings.queue_entry_timeout.count())},
        {"mathcore_state_poll_interval_sec", std::to_string(settings.mathcore_state_poll_interval.count())},
        {"mathcore_cancellation_grace_sec", std::to_string(settings.mathcore_cancellation_grace.count())},
        {"mathcore_instance_ttl_sec", std::to_string(settings.mathcore_instance_ttl.count())},
        {"mathcore_assignment_grace_sec", std::to_string(settings.mathcore_assignment_grace.count())},
        {"mathcore_instance_release_sec", std::to_string(settings.mathcore_instance_release.count())},
        {"mathcore_health_check_interval_sec", std::to_string(settings.mathcore_health_check_interval.count())},
    }};
}

void WriteDefaultSettings(std::ostream& output, const AppSettings& defaults) {
    for (const auto& [key, value] : SerializeSettings(defaults)) {
        output << key << '=' << value << '\n';
    }
}

std::string Trim(std::string value) {
    auto not_space = [](unsigned char ch) {
        return !std::isspace(ch);
    };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

std::unordered_map<std::string, std::string> ReadValues(const std::string& path) {
    std::unordered_map<std::string, std::string> values;
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        const size_t pos = line.find('=');
        if (pos == std::string::npos) {
            logger::log_error() << "Ignoring malformed settings.ini line: " << line << std::endl;
            continue;
        }
        values[Trim(line.substr(0, pos))] = Trim(line.substr(pos + 1));
    }
    return values;
}

void AddMissingDefaults(const std::string& path,
                        std::unordered_map<std::string, std::string>& values,
                        const AppSettings& defaults) {
    std::vector<std::pair<const char*, std::string>> missing;
    for (const auto& setting : SerializeSettings(defaults)) {
        if (values.find(setting.first) == values.end()) {
            missing.push_back(setting);
        }
    }
    if (missing.empty()) {
        return;
    }

    std::ofstream output(path, std::ios::app);
    if (!output.is_open()) {
        logger::log_error() << "Failed to add missing defaults to " << path << std::endl;
        return;
    }

    output << '\n';
    for (const auto& [key, value] : missing) {
        output << key << '=' << value << '\n';
        values[key] = value;
        logger::log() << "Added missing setting " << key << '=' << value << " to " << path << std::endl;
    }
}

std::optional<int> ParseInt(const std::unordered_map<std::string, std::string>& values,
                            const std::string& key,
                            int min_value) {
    auto it = values.find(key);
    if (it == values.end()) {
        logger::log_error() << "settings.ini missing " << key << "; using default" << std::endl;
        return std::nullopt;
    }

    try {
        size_t parsed = 0;
        int value = std::stoi(it->second, &parsed);
        if (parsed != it->second.size() || value < min_value) {
            throw std::invalid_argument("invalid range");
        }
        return value;
    } catch (const std::exception&) {
        logger::log_error() << "settings.ini invalid " << key << "=" << it->second << "; using default" << std::endl;
        return std::nullopt;
    }
}

}  // namespace

AppSettings LoadAppSettings(const std::string& path) {
    AppSettings settings;
    {
        std::ifstream probe(path);
        if (!probe.good()) {
            std::ofstream output(path, std::ios::trunc);
            WriteDefaultSettings(output, settings);
            logger::log() << "Created default settings.ini" << std::endl;
            return settings;
        }
    }

    auto values = ReadValues(path);
    AddMissingDefaults(path, values, settings);
    if (auto it = values.find("nats_url"); it != values.end() && !it->second.empty()) {
        settings.nats_url = it->second;
    } else {
        logger::log_error() << "settings.ini missing or empty nats_url; using default" << std::endl;
    }
    if (auto value = ParseInt(values, "nats_reconnect_interval_sec", 1)) {
        settings.nats_reconnect_interval = std::chrono::seconds(*value);
    }
    if (auto value = ParseInt(values, "queue_entry_timeout_sec", 1)) {
        settings.queue_entry_timeout = std::chrono::seconds(*value);
    }
    if (auto value = ParseInt(values, "mathcore_state_poll_interval_sec", 1)) {
        settings.mathcore_state_poll_interval = std::chrono::seconds(*value);
    }
    if (auto value = ParseInt(values, "mathcore_cancellation_grace_sec", 1)) {
        settings.mathcore_cancellation_grace = std::chrono::seconds(*value);
    }
    if (auto value = ParseInt(values, "mathcore_instance_ttl_sec", 1)) {
        settings.mathcore_instance_ttl = std::chrono::seconds(*value);
    }
    if (auto value = ParseInt(values, "mathcore_assignment_grace_sec", 0)) {
        settings.mathcore_assignment_grace = std::chrono::seconds(*value);
    }
    if (auto value = ParseInt(values, "mathcore_instance_release_sec", 1)) {
        settings.mathcore_instance_release = std::chrono::seconds(*value);
    }
    if (auto value = ParseInt(values, "mathcore_health_check_interval_sec", 1)) {
        settings.mathcore_health_check_interval = std::chrono::seconds(*value);
    }
    return settings;
}

bool AppSettingsEqual(const AppSettings& lhs, const AppSettings& rhs) {
    return SerializeSettings(lhs) == SerializeSettings(rhs);
}

void LogAppSettingsChanges(const AppSettings& old_settings, const AppSettings& new_settings) {
    const auto old_values = SerializeSettings(old_settings);
    const auto new_values = SerializeSettings(new_settings);
    for (size_t i = 0; i < old_values.size(); ++i) {
        if (old_values[i].second != new_values[i].second) {
            logger::log() << "Setting [" << old_values[i].first << "] changed from [" << old_values[i].second
                          << "] to [" << new_values[i].second << "]" << std::endl;
        }
    }
}
