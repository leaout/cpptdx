/**
 * Created by chenly on 5/7/24.
 * Description
 **/
#pragma once

#include <string>
#include <vector>
#include <map>
#include <memory>
#include <utility>
#ifdef YAML_CPP_AVAILABLE
#include <yaml-cpp/yaml.h>
#endif

namespace cpptdx {
using namespace std;

class Config {
    Config() = default;

public:
    Config(const Config&) = delete;
    Config(const Config&&) = delete;
    Config& operator=(const Config&) = delete;
    Config& operator=(const Config&&) = delete;

    static Config* get_instance() {
        static Config config;
        return &config;
    }
    vector<pair<string, string>> tdx_hosts;
    vector<pair<string, string>> exhq_hosts;
    string port;
    string database_path = "data/cpptdx.duckdb";
    bool history_sync_enabled = true;
    int history_sync_close_hour = 15;
    int history_sync_close_minute = 10;
    int history_sync_initial_daily_bars = 260;
    int history_sync_request_interval_ms = 500;
    int history_sync_retry_interval_minutes = 15;
    vector<pair<unsigned short, string>> history_sync_indices = {
        {1, "000001"}, {0, "399001"}, {0, "399006"}, {1, "000300"}
    };

    bool load_config(const string& config_file) {
#ifdef YAML_CPP_AVAILABLE
        YAML::Node config;
        try {
            config = YAML::LoadFile(config_file);
        } catch (YAML::BadFile& e) {
            return false;
        }
        try {
            tdx_hosts.clear();
            exhq_hosts.clear();
            port = config["server"]["port"].as<string>();
            if (config["database"] && config["database"]["path"]) {
                database_path = config["database"]["path"].as<string>();
            }
            const auto history_sync = config["history_sync"];
            if (history_sync) {
                if (history_sync["enabled"]) history_sync_enabled = history_sync["enabled"].as<bool>();
                if (history_sync["close_time"]) {
                    const auto close_time = history_sync["close_time"].as<string>();
                    if (close_time.size() != 5 || close_time[2] != ':' ||
                        close_time.find_first_not_of("0123456789:") != string::npos) return false;
                    const auto separator = close_time.find(':');
                    history_sync_close_hour = stoi(close_time.substr(0, separator));
                    history_sync_close_minute = stoi(close_time.substr(separator + 1));
                    if (history_sync_close_hour < 0 || history_sync_close_hour > 23 ||
                        history_sync_close_minute < 0 || history_sync_close_minute > 59) return false;
                }
                if (history_sync["initial_daily_bars"])
                    history_sync_initial_daily_bars = history_sync["initial_daily_bars"].as<int>();
                if (history_sync["request_interval_ms"])
                    history_sync_request_interval_ms = history_sync["request_interval_ms"].as<int>();
                if (history_sync["retry_interval_minutes"])
                    history_sync_retry_interval_minutes = history_sync["retry_interval_minutes"].as<int>();
                if (history_sync["indices"]) {
                    history_sync_indices.clear();
                    for (const auto& index : history_sync["indices"]) {
                        const auto market = index["market"].as<unsigned short>();
                        const auto code = index["code"].as<string>();
                        if (market > 1 || code.empty()) return false;
                        history_sync_indices.emplace_back(market, code);
                    }
                }
                if (history_sync_initial_daily_bars < 0 || history_sync_initial_daily_bars > 800 ||
                    history_sync_request_interval_ms < 0 || history_sync_retry_interval_minutes < 1) return false;
            }
            auto nodeAbility = config["tdx"]["hosts"];
            tdx_hosts.reserve(nodeAbility.size());
            for (auto eg : nodeAbility) {
                tdx_hosts.emplace_back(std::make_pair(eg["host"].as<std::string>(), eg["port"].as<std::string>()));
            }
            auto exhq = config["exhq"]["hosts"];
            if (exhq) {
                exhq_hosts.reserve(exhq.size());
                for (auto host : exhq) exhq_hosts.emplace_back(host["host"].as<std::string>(), host["port"].as<std::string>());
            }
            return true;
        } catch (const YAML::Exception&) {
            return false;
        }
#else
        (void)config_file;
        port = "8022";
        database_path = "data/cpptdx.duckdb";
        tdx_hosts.emplace_back(std::make_pair("119.147.212.81", "7709"));
        tdx_hosts.emplace_back(std::make_pair("119.147.212.81", "7709"));
        return true;
#endif
    }
};
}
