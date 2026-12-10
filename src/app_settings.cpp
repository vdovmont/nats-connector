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

struct DurationSettingDescriptor {
    const char* name;
    std::chrono::seconds AppSettings::* member;
    int minimum;
};

struct StringSettingDescriptor {
    const char* name;
    std::string AppSettings::* member;
    bool (*validator)(const std::string&);
    const char* validation_error;
};

bool IsValidNatsUrl(const std::string& value) { return value.rfind("nats://", 0) == 0; }

constexpr std::array kStringSettingDescriptors{
    StringSettingDescriptor{"nats_url", &AppSettings::nats_url, IsValidNatsUrl, "value must start with nats://"},
};

constexpr std::array kDurationSettingDescriptors{
    DurationSettingDescriptor{"nats_reconnect_interval_sec", &AppSettings::nats_reconnect_interval, 1},
    DurationSettingDescriptor{"queue_entry_timeout_sec", &AppSettings::queue_entry_timeout, 1},
    DurationSettingDescriptor{"queue_assignment_timeout_sec", &AppSettings::queue_assignment_timeout, 1},
    DurationSettingDescriptor{"mathcore_state_poll_interval_sec", &AppSettings::mathcore_state_poll_interval, 1},
    DurationSettingDescriptor{"mathcore_cancellation_grace_sec", &AppSettings::mathcore_cancellation_grace, 1},
    DurationSettingDescriptor{"mathcore_instance_ttl_sec", &AppSettings::mathcore_instance_ttl, 1},
    DurationSettingDescriptor{"mathcore_assignment_grace_sec", &AppSettings::mathcore_assignment_grace, 0},
    DurationSettingDescriptor{"mathcore_instance_release_sec", &AppSettings::mathcore_instance_release, 1},
    DurationSettingDescriptor{"mathcore_health_check_interval_sec", &AppSettings::mathcore_health_check_interval, 1},
};

using SerializedSettings = std::array<std::pair<const char*, std::string>,
                                      kStringSettingDescriptors.size() + kDurationSettingDescriptors.size()>;

SerializedSettings SerializeSettings(const AppSettings& settings) {
    SerializedSettings serialized;
    for (size_t i = 0; i < kStringSettingDescriptors.size(); ++i) {
        const auto& descriptor = kStringSettingDescriptors[i];
        serialized[i] = {descriptor.name, settings.*descriptor.member};
    }
    for (size_t i = 0; i < kDurationSettingDescriptors.size(); ++i) {
        const auto& descriptor = kDurationSettingDescriptors[i];
        serialized[i + kStringSettingDescriptors.size()] = {descriptor.name,
                                                            std::to_string((settings.*descriptor.member).count())};
    }
    return serialized;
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
    for (const auto& descriptor : kStringSettingDescriptors) {
        const auto value = values.find(descriptor.name);
        if (value != values.end() && descriptor.validator(value->second)) {
            settings.*descriptor.member = value->second;
        } else {
            logger::log_error() << "settings.ini invalid " << descriptor.name << "; " << descriptor.validation_error
                                << "; using default" << std::endl;
        }
    }
    for (const auto& descriptor : kDurationSettingDescriptors) {
        if (auto value = ParseInt(values, descriptor.name, descriptor.minimum)) {
            settings.*descriptor.member = std::chrono::seconds(*value);
        }
    }
    return settings;
}

std::vector<std::pair<std::string, std::string>> GetAppSettingsValues(const AppSettings& settings) {
    std::vector<std::pair<std::string, std::string>> values;
    values.reserve(SerializedSettings{}.size());
    for (const auto& [name, value] : SerializeSettings(settings)) {
        values.emplace_back(name, value);
    }
    return values;
}

bool ApplyAppSetting(AppSettings& settings, const std::string& name, const std::string& value, std::string& error) {
    const auto string_descriptor = std::find_if(kStringSettingDescriptors.begin(),
                                                kStringSettingDescriptors.end(),
                                                [&](const auto& item) { return name == item.name; });
    if (string_descriptor != kStringSettingDescriptors.end()) {
        if (!string_descriptor->validator(value)) {
            error = "invalid value for " + name + ": " + string_descriptor->validation_error;
            return false;
        }
        settings.*string_descriptor->member = value;
        return true;
    }

    const auto descriptor = std::find_if(kDurationSettingDescriptors.begin(),
                                         kDurationSettingDescriptors.end(),
                                         [&](const auto& item) { return name == item.name; });
    if (descriptor == kDurationSettingDescriptors.end()) {
        error = "unknown setting: " + name;
        return false;
    }

    int parsed_value = 0;
    try {
        size_t parsed = 0;
        parsed_value = std::stoi(value, &parsed);
        if (parsed != value.size() || parsed_value < descriptor->minimum) {
            throw std::invalid_argument("invalid range");
        }
    } catch (const std::exception&) {
        error = "invalid value for " + name + ": " + value;
        return false;
    }

    settings.*descriptor->member = std::chrono::seconds(parsed_value);
    return true;
}

bool SaveAppSettings(const std::string& path, const AppSettings& settings, std::string& error) {
    const auto serialized = SerializeSettings(settings);
    std::unordered_map<std::string, std::string> replacements;
    for (const auto& [name, value] : serialized) replacements[name] = value;

    std::vector<std::string> lines;
    std::unordered_map<std::string, bool> found;
    {
        std::ifstream input(path);
        std::string line;
        while (std::getline(input, line)) {
            const std::string trimmed = Trim(line);
            if (!trimmed.empty() && trimmed[0] != '#' && trimmed[0] != ';') {
                const size_t separator = trimmed.find('=');
                if (separator != std::string::npos) {
                    const std::string name = Trim(trimmed.substr(0, separator));
                    auto replacement = replacements.find(name);
                    if (replacement != replacements.end()) {
                        line = name + '=' + replacement->second;
                        found[name] = true;
                    }
                }
            }
            lines.push_back(std::move(line));
        }
    }

    for (const auto& [name, value] : serialized) {
        if (!found[name]) lines.push_back(std::string(name) + '=' + value);
    }

    std::ofstream output(path, std::ios::trunc);
    if (!output.is_open()) {
        error = "failed to open settings file for writing";
        return false;
    }
    for (const auto& line : lines) output << line << '\n';
    if (!output.good()) {
        error = "failed to write settings file";
        return false;
    }
    return true;
}

bool AppSettingsEqual(const AppSettings& lhs, const AppSettings& rhs) {
    return SerializeSettings(lhs) == SerializeSettings(rhs);
}

std::vector<std::string> DescribeAppSettingsChanges(const AppSettings& old_settings, const AppSettings& new_settings) {
    const auto old_values = SerializeSettings(old_settings);
    const auto new_values = SerializeSettings(new_settings);
    std::vector<std::string> changes;
    for (size_t i = 0; i < old_values.size(); ++i) {
        if (old_values[i].second != new_values[i].second) {
            changes.push_back("Setting [" + std::string(old_values[i].first) + "] changed from [" +
                              old_values[i].second + "] to [" + new_values[i].second + "]");
        }
    }
    return changes;
}

void LogAppSettingsChanges(const AppSettings& old_settings, const AppSettings& new_settings) {
    for (const auto& change : DescribeAppSettingsChanges(old_settings, new_settings)) {
        logger::log() << change << std::endl;
    }
}
