#pragma once

#include <chrono>
#include <string>
#include <utility>
#include <vector>

struct AppSettings {
    std::string nats_url = "nats://localhost:4222";
    std::chrono::seconds nats_reconnect_interval{5};
    std::chrono::seconds queue_entry_timeout{86400};
    std::chrono::seconds queue_assignment_timeout{20};
    std::chrono::seconds mathcore_state_poll_interval{1};
    std::chrono::seconds mathcore_cancellation_grace{5};
    std::chrono::seconds mathcore_instance_ttl{5};
    std::chrono::seconds mathcore_assignment_grace{5};
    std::chrono::seconds mathcore_instance_release{10};
    std::chrono::seconds mathcore_health_check_interval{1};
};

AppSettings LoadAppSettings(const std::string& path = "settings.ini");
std::vector<std::pair<std::string, std::string>> GetAppSettingsValues(const AppSettings& settings);
bool ApplyAppSetting(AppSettings& settings, const std::string& name, const std::string& value, std::string& error);
bool SaveAppSettings(const std::string& path, const AppSettings& settings, std::string& error);
bool AppSettingsEqual(const AppSettings& lhs, const AppSettings& rhs);
std::vector<std::string> DescribeAppSettingsChanges(const AppSettings& old_settings, const AppSettings& new_settings);
void LogAppSettingsChanges(const AppSettings& old_settings, const AppSettings& new_settings);
