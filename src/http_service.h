#pragma once
#include <map>
#include <set>
#include "include/tdxhq_api.h"
#include "httplib/httplib.h"
#include "storage/market_store.h"
#include "include/tdxexhq_api.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <thread>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace cpptdx {

class RequestGate {
public:
    explicit RequestGate(std::size_t max_waiters) : max_waiters_(max_waiters) {}

    bool acquire_for(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (busy_ && waiting_ >= max_waiters_) return false;
        ++waiting_;
        const bool acquired = condition_.wait_for(lock, timeout, [this] { return !busy_; });
        --waiting_;
        if (!acquired) return false;
        busy_ = true;
        return true;
    }

    void release() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            busy_ = false;
        }
        condition_.notify_one();
    }

private:
    const std::size_t max_waiters_;
    std::size_t waiting_ = 0;
    bool busy_ = false;
    std::mutex mutex_;
    std::condition_variable condition_;
};

class HttpServer {
public:
    HttpServer();
    ~HttpServer();
    void start(const std::string& host, int port);
    void stop();

private:
    void setup_routes();
    void history_sync_loop();
    void run_history_sync(std::uint32_t trade_date);
    void handle_get_security_count(const httplib::Request& req, httplib::Response& res, bool local = false);
    void handle_get_local_klines(const httplib::Request& req, httplib::Response& res, bool index_bars);
    void handle_get_local_k_data(const httplib::Request& req, httplib::Response& res);
    void handle_intraday_data(const httplib::Request& req, httplib::Response& res, int kind);
    void handle_local_intraday_data(const httplib::Request& req, httplib::Response& res, int kind);
    void handle_company_info(const httplib::Request& req, httplib::Response& res, bool content, bool local);
    void handle_xdxr_info(const httplib::Request& req, httplib::Response& res, bool local);
    void handle_exhq(const httplib::Request& req, httplib::Response& res, int kind);
    void handle_block_info(const httplib::Request& req, httplib::Response& res, int operation, bool local);
    void handle_get_snapshots(const httplib::Request& req, httplib::Response& res, bool local = false);
    void handle_get_security_list(const httplib::Request& req, httplib::Response& res, bool local = false);
    void handle_get_klines(const httplib::Request& req, httplib::Response& res, bool index_bars);
    bool try_serve_cached_klines(const httplib::Request& req, httplib::Response& res, bool index_bars);
    void handle_get_k_data(const httplib::Request& req, httplib::Response& res);
    void handle_get_finance_info(const httplib::Request& req, httplib::Response& res, bool local);

private:
    struct TradeDateCacheEntry {
        std::string date;
        std::string source;
        std::chrono::steady_clock::time_point checked_at;
    };

    std::shared_ptr<TdxHqApi> tdx_hq_api_;
    std::shared_ptr<TdxExHqApi> tdx_ex_hq_api_;
    std::unique_ptr<MarketStore> market_store_;
    std::unique_ptr<httplib::Server> server_;
    RequestGate hq_request_gate_{6};
    RequestGate exhq_request_gate_{6};
    std::mutex trade_date_cache_mutex_;
    std::unordered_map<std::string, TradeDateCacheEntry> trade_date_cache_;
    std::thread server_thread_;
    std::thread tdx_thread_;
    std::thread exhq_thread_;
    std::thread history_sync_thread_;
    std::thread minute_backfill_thread_;
    std::mutex minute_backfill_mutex_;
    nlohmann::json minute_backfill_status_ = {{"state", "idle"}};
    using MinuteTargets = std::map<std::string, std::set<std::string>>;
    void run_minute_backfill(const MinuteTargets& targets);
    std::atomic_bool running_{false};
    std::atomic_bool hq_connected_{false};
    std::mutex history_sync_control_mutex_;
    bool history_sync_run_active_ = false;
    bool history_sync_manual_backfill_pending_ = false;
    std::string hq_primary_host_;
    std::string hq_primary_port_;
    mutable std::mutex history_sync_status_mutex_;
    std::string history_sync_runtime_state_ = "idle";
    std::string history_sync_runtime_message_;
    std::uint32_t history_sync_runtime_date_ = 0;
    std::uint32_t history_sync_runtime_total_ = 0;
    std::uint32_t history_sync_runtime_completed_ = 0;
    std::uint32_t history_sync_runtime_failed_ = 0;
    std::uint32_t history_sync_runtime_upstreams_ = 0;
};

int run_server();

}
