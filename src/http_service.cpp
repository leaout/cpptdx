#include "http_service.h"
#include "config.h"
#include "msg/get_block_info.h"
#include <httplib/httplib.h>
#include "json/json.hpp"
#include <boost/asio.hpp>
#include <algorithm>
#include <fstream>
#include <sstream>
#include <thread>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <functional>
#include <iostream>
#include <mutex>
#include <ctime>
#include <unordered_set>

namespace cpptdx {

namespace {
std::uint32_t trade_date_number(const Kline& kline) {
    const int year = kline.year ? kline.year : static_cast<int>(kline.datetime / 100000000LL);
    const int month = kline.month ? kline.month : static_cast<int>((kline.datetime / 1000000LL) % 100);
    const int day = kline.day ? kline.day : static_cast<int>((kline.datetime / 10000LL) % 100);
    if (year < 1990 || year > 2200 || month < 1 || month > 12 || day < 1 || day > 31) return 0;
    return static_cast<std::uint32_t>(year * 10000 + month * 100 + day);
}

std::string trade_date_from_kline(const Kline& kline) {
    const auto numeric_date = trade_date_number(kline);
    if (!numeric_date) return {};
    const auto two_digits = [](std::uint32_t value) {
        return value < 10 ? "0" + std::to_string(value) : std::to_string(value);
    };
    return std::to_string(numeric_date / 10000) + "-" +
        two_digits((numeric_date / 100) % 100) + "-" + two_digits(numeric_date % 100);
}

std::tm local_time_now() {
    const std::time_t now = std::time(nullptr);
    std::tm value{};
#ifdef _WIN32
    localtime_s(&value, &now);
#else
    localtime_r(&now, &value);
#endif
    return value;
}

std::uint32_t local_date_number(const std::tm& value) {
    return static_cast<std::uint32_t>((value.tm_year + 1900) * 10000 + (value.tm_mon + 1) * 100 + value.tm_mday);
}

bool hq_endpoint_reachable(const std::string& host, const std::string& port,
                           std::chrono::milliseconds timeout) {
    boost::system::error_code address_error;
    const auto address = boost::asio::ip::make_address(host, address_error);
    if (address_error) return false;
    int port_number = 0;
    try {
        port_number = std::stoi(port);
    } catch (...) {
        return false;
    }
    if (port_number < 1 || port_number > 65535) return false;

    boost::asio::io_context io;
    boost::asio::ip::tcp::socket socket(io);
    boost::asio::steady_timer timer(io);
    bool connected = false;
    socket.async_connect(boost::asio::ip::tcp::endpoint(
                             address, static_cast<unsigned short>(port_number)),
                         [&](const boost::system::error_code& error) {
                             connected = !error;
                             timer.cancel();
                         });
    timer.expires_after(timeout);
    timer.async_wait([&](const boost::system::error_code& error) {
        if (!error) {
            boost::system::error_code ignored;
            socket.close(ignored);
        }
    });
    io.run();
    return connected;
}

bool is_a_share_code(Market market, const std::string& code) {
    if (code.size() != 6 || code.find_first_not_of("0123456789") != std::string::npos) return false;
    const auto prefix = code.substr(0, 3);
    if (market == Market::kSZ) {
        return prefix == "000" || prefix == "001" || prefix == "002" || prefix == "003" ||
            prefix == "300" || prefix == "301";
    }
    return prefix == "600" || prefix == "601" || prefix == "603" || prefix == "605" ||
        prefix == "688" || prefix == "689";
}

bool valid_iso_date(const std::string& value) {
    if (value.size() != 10 || value[4] != '-' || value[7] != '-') return false;
    const std::string digits = value.substr(0, 4) + value.substr(5, 2) + value.substr(8, 2);
    if (digits.find_first_not_of("0123456789") != std::string::npos) return false;
    const int year = std::stoi(value.substr(0, 4));
    const int month = std::stoi(value.substr(5, 2));
    const int day = std::stoi(value.substr(8, 2));
    if (year < 1990 || year > 2200 || month < 1 || month > 12) return false;
    static const int month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int maximum_day = month_days[month - 1];
    if (month == 2 && (year % 400 == 0 || (year % 4 == 0 && year % 100 != 0))) ++maximum_day;
    return day >= 1 && day <= maximum_day;
}
}  // namespace

HttpServer::HttpServer()
    : running_(false) {
    tdx_hq_api_ = create_tdx_hq_api();
    tdx_ex_hq_api_ = create_tdx_ex_hq_api();
    market_store_ = std::make_unique<MarketStore>(Config::get_instance()->database_path);
    server_ = std::make_unique<httplib::Server>();
    // TDX calls are synchronous and serialized by each API connection. Keep
    // HTTP concurrency bounded so a slow upstream cannot grow an unbounded
    // number of waiting request threads.
    server_->new_task_queue = []() -> httplib::TaskQueue* {
        return new httplib::ThreadPool(16, 16, 128);
    };
}

HttpServer::~HttpServer() {
    stop();
}

void HttpServer::start(const std::string& host, int port) {
    bool expected = false;
    if (!running_.compare_exchange_strong(expected, true)) return;

    tdx_thread_ = std::thread([this]() {
        auto config = Config::get_instance();
        for (auto& h : config->tdx_hosts) {
            if (tdx_hq_api_->connect(h.first, h.second)) {
                hq_primary_host_ = h.first;
                hq_primary_port_ = h.second;
                hq_connected_ = true;
                break;
            }
        }
    });
    exhq_thread_ = std::thread([this]() {
        auto config = Config::get_instance();
        for (auto& host : config->exhq_hosts) {
            if (tdx_ex_hq_api_->connect(host.first, host.second)) break;
        }
    });

    if (Config::get_instance()->history_sync_enabled) {
        history_sync_thread_ = std::thread([this]() { history_sync_loop(); });
    }

    setup_routes();

    server_thread_ = std::thread([this, host, port]() {
        server_->listen(host, port);
    });
}

void HttpServer::stop() {
    running_ = false;
    if (server_ && server_->is_running()) server_->stop();
    if (server_thread_.joinable()) server_thread_.join();
    if (minute_backfill_thread_.joinable()) minute_backfill_thread_.join();
    if (history_sync_thread_.joinable()) history_sync_thread_.join();
    if (tdx_thread_.joinable()) tdx_thread_.join();
    if (exhq_thread_.joinable()) exhq_thread_.join();
}

void HttpServer::history_sync_loop() {
    auto* config = Config::get_instance();
    std::uint32_t scheduled_date = 0;
    auto next_attempt = std::chrono::steady_clock::time_point::min();
    while (running_) {
        const auto local = local_time_now();
        const auto date = local_date_number(local);
        const int minute_of_day = local.tm_hour * 60 + local.tm_min;
        const int close_minute = config->history_sync_close_hour * 60 + config->history_sync_close_minute;
        if (date != scheduled_date) {
            scheduled_date = date;
            next_attempt = std::chrono::steady_clock::time_point::min();
        }

        bool manual_backfill_pending = false;
        {
            std::lock_guard<std::mutex> lock(history_sync_control_mutex_);
            manual_backfill_pending = history_sync_manual_backfill_pending_;
        }
        const bool is_weekday = local.tm_wday >= 1 && local.tm_wday <= 5;
        const bool after_close = minute_of_day >= close_minute;
        const bool storage_ready = config->history_sync_enabled && market_store_ && market_store_->available();

        if (storage_ready && manual_backfill_pending) {
            if (!is_weekday || !after_close) {
                std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
                history_sync_runtime_state_ = "queued";
                history_sync_runtime_message_ = "one-year backfill is queued until after market close on a weekday";
            } else if (!hq_connected_) {
                std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
                history_sync_runtime_state_ = "waiting_for_connection";
                history_sync_runtime_message_ = "one-year backfill is queued while HQ reconnects";
            } else {
                bool claimed = false;
                {
                    std::lock_guard<std::mutex> lock(history_sync_control_mutex_);
                    if (history_sync_manual_backfill_pending_ && !history_sync_run_active_) {
                        history_sync_manual_backfill_pending_ = false;
                        history_sync_run_active_ = true;
                        claimed = true;
                    }
                }
                if (claimed) {
                    next_attempt = std::chrono::steady_clock::now() +
                        std::chrono::minutes(config->history_sync_retry_interval_minutes);
                    if (market_store_->reset_history_backfill_progress(date)) {
                        run_history_sync(date);
                    } else {
                        std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
                        history_sync_runtime_state_ = "partial";
                        history_sync_runtime_message_ = "could not reset backfill progress; no history was requested";
                    }
                    std::lock_guard<std::mutex> lock(history_sync_control_mutex_);
                    history_sync_run_active_ = false;
                }
            }
        } else if (storage_ready && is_weekday && after_close) {
            if (market_store_->history_sync_date_complete(date)) {
                std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
                history_sync_runtime_state_ = "completed";
                history_sync_runtime_date_ = date;
            } else if (!hq_connected_) {
                std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
                history_sync_runtime_state_ = "waiting_for_connection";
                history_sync_runtime_message_ = "HQ is not connected; will retry automatically";
            } else if (minute_of_day >= 22 * 60) {
                const auto persisted = market_store_->get_history_sync_status();
                const bool run_today = persisted.value("trade_date", 0U) == date;
                if (!run_today) {
                    // If the service was offline at the scheduled time, still catch up after close.
                    bool claimed = false;
                    {
                        std::lock_guard<std::mutex> lock(history_sync_control_mutex_);
                        if (!history_sync_run_active_ && !history_sync_manual_backfill_pending_) {
                            history_sync_run_active_ = true;
                            claimed = true;
                        }
                    }
                    if (claimed) {
                        run_history_sync(date);
                        std::lock_guard<std::mutex> lock(history_sync_control_mutex_);
                        history_sync_run_active_ = false;
                    }
                } else {
                    const auto total = persisted.value("total", 0U);
                    const auto completed = persisted.value("completed", 0U);
                    const auto failed = persisted.value("failed", 0U) + 1;
                    const std::string message = "retry window ended; unprocessed instruments remain";
                    market_store_->update_history_sync_run(date, "partial_final", total, completed, failed, message);
                    std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
                    history_sync_runtime_state_ = "partial_final";
                    history_sync_runtime_message_ = message;
                    history_sync_runtime_date_ = date;
                    history_sync_runtime_total_ = total;
                    history_sync_runtime_completed_ = completed;
                    history_sync_runtime_failed_ = failed;
                }
            } else if (std::chrono::steady_clock::now() >= next_attempt) {
                next_attempt = std::chrono::steady_clock::now() +
                    std::chrono::minutes(config->history_sync_retry_interval_minutes);
                bool claimed = false;
                {
                    std::lock_guard<std::mutex> lock(history_sync_control_mutex_);
                    if (!history_sync_run_active_ && !history_sync_manual_backfill_pending_) {
                        history_sync_run_active_ = true;
                        claimed = true;
                    }
                }
                if (claimed) {
                    run_history_sync(date);
                    std::lock_guard<std::mutex> lock(history_sync_control_mutex_);
                    history_sync_run_active_ = false;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(30));
    }
}

void HttpServer::run_history_sync(std::uint32_t trade_date) {
    const auto config = Config::get_instance();
    auto set_runtime = [this, trade_date](const std::string& state, const std::string& message,
                                          std::uint32_t total, std::uint32_t completed,
                                          std::uint32_t failed) {
        std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
        history_sync_runtime_state_ = state;
        history_sync_runtime_message_ = message;
        history_sync_runtime_date_ = trade_date;
        history_sync_runtime_total_ = total;
        history_sync_runtime_completed_ = completed;
        history_sync_runtime_failed_ = failed;
    };
    auto with_hq_gate = [this](auto&& operation) {
        if (!running_ || !hq_request_gate_.acquire_for(std::chrono::seconds(5))) return false;
        struct GateRelease {
            RequestGate* gate;
            ~GateRelease() { gate->release(); }
        } release{&hq_request_gate_};
        try {
            operation();
            return true;
        } catch (const std::exception& error) {
            std::clog << "history_sync request exception: " << error.what() << std::endl;
            return false;
        } catch (...) {
            std::clog << "history_sync request failed with unknown exception" << std::endl;
            return false;
        }
    };
    auto throttle = [&]() {
        if (config->history_sync_request_interval_ms > 0 && running_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(config->history_sync_request_interval_ms));
        }
    };

    {
        std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
        history_sync_runtime_upstreams_ = 0;
    }
    set_runtime("checking_market_data", "checking whether today's index bar is available", 0, 0, 0);
    std::vector<Kline> index_probe;
    if (!with_hq_gate([&]() {
            index_probe = tdx_hq_api_->get_index_bars(Category::kDayK, Market::kSH, "000001", 0, 1);
        })) {
        market_store_->update_history_sync_run(trade_date, "partial", 0, 0, 1, "could not acquire HQ request gate");
        set_runtime("partial", "could not acquire HQ request gate", 0, 0, 1);
        return;
    }
    throttle();
    if (index_probe.empty()) {
        market_store_->update_history_sync_run(trade_date, "partial", 0, 0, 1, "index daily bar request returned no rows");
        set_runtime("partial", "index daily bar request returned no rows; will retry", 0, 0, 1);
        return;
    }
    const auto index_bar_date = trade_date_number(index_probe.front());
    if (index_bar_date < trade_date) {
        const auto local = local_time_now();
        const bool retry_expired = local.tm_hour >= 20;
        const auto state = retry_expired ? "no_trade_data" : "waiting_for_close_data";
        const auto message = retry_expired
            ? "no index daily bar for this date after waiting until 20:00"
            : "upstream has not published today's index daily bar; retrying later";
        market_store_->update_history_sync_run(trade_date, state, 0, 0, 0, message);
        set_runtime(state, message, 0, 0, 0);
        return;
    }
    market_store_->save_index_klines(Market::kSH, Category::kDayK, "000001", index_probe);

    struct MarketWork {
        Market market;
        std::vector<SecurityInfo> securities;
        std::unordered_set<std::string> done;
        std::unordered_set<std::string> backfilled;
        bool available = true;
    };
    std::vector<MarketWork> markets;
    std::uint32_t failed = 0;
    for (const auto market : {Market::kSZ, Market::kSH}) {
        MarketWork work;
        work.market = market;
        std::size_t remote_count = 0;
        if (!with_hq_gate([&]() { remote_count = tdx_hq_api_->get_security_count(market); })) {
            work.available = false;
            ++failed;
            markets.push_back(std::move(work));
            continue;
        }
        throttle();
        if (remote_count == 0) {
            work.available = false;
            ++failed;
            markets.push_back(std::move(work));
            continue;
        }

        const auto cached_count = market_store_->get_security_count(market);
        if (cached_count >= remote_count) {
            work.securities = market_store_->get_security_list(market, 0,
                static_cast<std::uint32_t>(std::min<std::size_t>(remote_count, 65535)));
        }
        if (work.securities.size() < remote_count) {
            work.securities.clear();
            for (std::uint32_t start = 0; start < remote_count && start <= 65535; start += 1000) {
                std::vector<SecurityInfo> page;
                const bool fetched = with_hq_gate([&]() {
                    page = tdx_hq_api_->get_security_list(market, static_cast<unsigned short>(start));
                });
                if (!fetched) {
                    work.available = false;
                    ++failed;
                    break;
                }
                throttle();
                if (page.empty()) break;
                market_store_->save_security_list(market, start, page);
                work.securities.insert(work.securities.end(), page.begin(), page.end());
                if (page.size() < 1000) break;
            }
        }
        if (work.securities.empty()) {
            work.available = false;
            ++failed;
        } else if (work.securities.size() < remote_count) {
            work.available = false;
            ++failed;
        }
        for (const auto& code : market_store_->get_history_sync_done_codes(trade_date, market)) {
            work.done.insert(code);
        }
        if (config->history_sync_initial_daily_bars > 0) {
            for (const auto& code : market_store_->get_history_backfill_done_codes(market)) {
                work.backfilled.insert(code);
            }
        }
        markets.push_back(std::move(work));
    }

    std::uint32_t total = static_cast<std::uint32_t>(config->history_sync_indices.size());
    for (const auto& work : markets) {
        total += static_cast<std::uint32_t>(std::count_if(work.securities.begin(), work.securities.end(),
            [&work](const SecurityInfo& security) { return is_a_share_code(work.market, security.code); }));
    }
    std::uint32_t completed = 0;
    for (const auto& work : markets) {
        for (const auto& security : work.securities) {
            if (is_a_share_code(work.market, security.code) && work.done.count(security.code)) ++completed;
        }
    }
    for (const auto& [market_id, code] : config->history_sync_indices) {
        const auto market = static_cast<Market>(market_id);
        const auto done = market_store_->get_history_sync_done_codes(trade_date, market);
        if (std::find(done.begin(), done.end(), "index:" + code) != done.end()) ++completed;
    }
    market_store_->prune_history_sync_items(trade_date);
    market_store_->update_history_sync_run(trade_date, "running", total, completed, failed,
                                           "daily bar sync is in progress");
    set_runtime("running", "saving daily bars into DuckDB", total, completed, failed);

    struct HistoryTask {
        Market market;
        std::string code;
        bool index_asset = false;
        bool backfilled = false;
    };
    struct HistoryClient {
        std::string host;
        std::string port;
        std::shared_ptr<TdxHqApi> api;
        bool primary = false;
    };

    std::vector<HistoryTask> tasks;
    std::unordered_set<std::string> scheduled;
    for (const auto& work : markets) {
        if (!work.available) continue;
        for (const auto& security : work.securities) {
            if (!is_a_share_code(work.market, security.code) || work.done.count(security.code)) continue;
            const auto key = std::to_string(static_cast<unsigned int>(work.market)) + ":" + security.code;
            if (scheduled.insert(key).second) {
                tasks.push_back({work.market, security.code, false,
                                 work.backfilled.count(security.code) != 0});
            }
        }
    }
    for (const auto& [market_id, code] : config->history_sync_indices) {
        const auto market = static_cast<Market>(market_id);
        const std::string stored_code = "index:" + code;
        const auto done = market_store_->get_history_sync_done_codes(trade_date, market);
        if (std::find(done.begin(), done.end(), stored_code) != done.end()) continue;
        const auto key = std::to_string(market_id) + ":" + stored_code;
        if (!scheduled.insert(key).second) continue;
        bool backfilled = false;
        if (config->history_sync_initial_daily_bars > 0) {
            const auto completed_backfills = market_store_->get_history_backfill_done_codes(market);
            backfilled = std::find(completed_backfills.begin(), completed_backfills.end(), stored_code) !=
                         completed_backfills.end();
        }
        tasks.push_back({market, code, true, backfilled});
    }

    std::vector<HistoryClient> clients;
    std::unordered_set<std::string> tried_hosts;
    if (hq_connected_ && !hq_primary_host_.empty() && tdx_hq_api_) {
        const auto primary_key = hq_primary_host_ + ":" + hq_primary_port_;
        tried_hosts.insert(primary_key);
        clients.push_back({hq_primary_host_, hq_primary_port_, tdx_hq_api_, true});
        std::clog << "history_sync enabled primary upstream host=" << primary_key << std::endl;
    }
    for (const auto& endpoint : config->tdx_hosts) {
        if (!running_ || tasks.empty()) break;
        if (endpoint.first == hq_primary_host_ && endpoint.second == hq_primary_port_) continue;
        const auto host_key = endpoint.first + ":" + endpoint.second;
        if (!tried_hosts.insert(host_key).second) continue;
        if (!hq_endpoint_reachable(endpoint.first, endpoint.second, std::chrono::seconds(2))) {
            std::clog << "history_sync excluded unreachable upstream host=" << host_key << std::endl;
            continue;
        }

        auto api = create_tdx_hq_api();
        bool connected = false;
        std::vector<Kline> probe;
        try {
            connected = api->connect(endpoint.first, endpoint.second);
            if (connected) {
                probe = api->get_security_bars(Category::kDayK, Market::kSZ, "000001", 0, 1);
            }
        } catch (const std::exception& error) {
            std::clog << "history_sync upstream probe failed host=" << host_key
                      << " error=" << error.what() << std::endl;
        } catch (...) {
            std::clog << "history_sync upstream probe failed host=" << host_key << std::endl;
        }
        const bool valid_probe = connected && !probe.empty() && std::all_of(probe.begin(), probe.end(),
            [trade_date](const Kline& bar) {
                const auto date = trade_date_number(bar);
                return date >= 19900101 && date <= trade_date;
            });
        if (!valid_probe) {
            std::clog << "history_sync excluded unverified upstream host=" << host_key << std::endl;
            continue;
        }
        std::clog << "history_sync enabled upstream host=" << host_key << std::endl;
        clients.push_back({endpoint.first, endpoint.second, std::move(api), false});
    }
    if (clients.empty()) {
        clients.push_back({hq_primary_host_, hq_primary_port_, tdx_hq_api_, true});
    }
    {
        std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
        history_sync_runtime_upstreams_ = static_cast<std::uint32_t>(clients.size());
    }
    std::clog << "history_sync parallel_workers=" << std::min(clients.size(), tasks.size())
              << " verified_upstreams=" << clients.size() << std::endl;

    std::atomic<std::uint32_t> completed_count{completed};
    std::atomic<std::uint32_t> failed_count{failed};
    std::atomic<std::uint32_t> processed_since_update{0};
    std::mutex progress_update_mutex;
    auto update_progress = [&]() {
        const auto done = completed_count.load();
        const auto errors = failed_count.load();
        market_store_->update_history_sync_run(trade_date, "running", total, done, errors,
                                               "daily bar sync is in progress");
        set_runtime("running", "saving daily bars into DuckDB", total, done, errors);
    };
    auto note_processed = [&]() {
        if (processed_since_update.fetch_add(1) + 1 < 50) return;
        std::lock_guard<std::mutex> lock(progress_update_mutex);
        const auto pending = processed_since_update.exchange(0);
        if (pending >= 50) update_progress();
        else processed_since_update.fetch_add(pending);
    };
    auto process_asset = [&](const HistoryTask& task, HistoryClient& client) {
        if (!running_) return;
        const std::string stored_code = task.index_asset ? "index:" + task.code : task.code;
        const bool do_backfill = config->history_sync_initial_daily_bars > 0 && !task.backfilled;
        const auto local_latest_date = task.index_asset
            ? market_store_->get_latest_index_daily_date(task.market, task.code)
            : market_store_->get_latest_daily_date(task.market, task.code);
        if (!do_backfill && local_latest_date >= trade_date) {
            if (market_store_->mark_history_sync_item(trade_date, task.market, stored_code, true, local_latest_date))
                completed_count.fetch_add(1);
            else
                failed_count.fetch_add(1);
            note_processed();
            return;
        }

        const auto requested = static_cast<unsigned short>(
            do_backfill ? config->history_sync_initial_daily_bars : 1);
        std::vector<Kline> bars;
        auto request_bars = [&]() {
            if (task.index_asset) {
                bars = client.api->get_index_bars(Category::kDayK, task.market, task.code, 0, requested);
            } else {
                bars = client.api->get_security_bars(Category::kDayK, task.market, task.code, 0, requested);
            }
        };
        bool fetched = false;
        if (client.primary) {
            fetched = with_hq_gate(request_bars);
        } else {
            try {
                request_bars();
                fetched = true;
            } catch (const std::exception& error) {
                std::clog << "history_sync request exception host=" << client.host
                          << " code=" << task.code << " error=" << error.what() << std::endl;
            } catch (...) {
                std::clog << "history_sync request failed host=" << client.host
                          << " code=" << task.code << std::endl;
            }
        }
        throttle();
        std::uint32_t latest_bar_date = 0;
        for (const auto& bar : bars) latest_bar_date = std::max(latest_bar_date, trade_date_number(bar));
        const bool bars_valid = !bars.empty() && std::all_of(bars.begin(), bars.end(),
            [trade_date](const Kline& bar) {
                const auto date = trade_date_number(bar);
                return date >= 19900101 && date <= trade_date;
            });
        bool ok = fetched && bars_valid;
        if (fetched && !bars.empty() && !bars_valid) {
            std::clog << "history_sync rejected invalid daily bars market=" << static_cast<int>(task.market)
                      << " code=" << task.code << " requested=" << requested << std::endl;
        }
        if (ok) {
            ok = task.index_asset
                ? market_store_->save_index_klines(task.market, Category::kDayK, task.code, bars)
                : market_store_->save_klines(task.market, Category::kDayK, task.code, bars);
        }
        if (do_backfill && !market_store_->mark_history_backfill_item(task.market, stored_code,
                                                                       ok, latest_bar_date)) {
            ok = false;
        }
        const bool saved_item = market_store_->mark_history_sync_item(trade_date, task.market, stored_code,
                                                                       ok, latest_bar_date);
        if (saved_item && ok) completed_count.fetch_add(1);
        else failed_count.fetch_add(1);
        note_processed();
    };

    std::atomic<std::size_t> next_task{0};
    std::vector<std::thread> workers;
    const auto worker_count = std::min(clients.size(), tasks.size());
    workers.reserve(worker_count);
    for (std::size_t worker_index = 0; worker_index < worker_count; ++worker_index) {
        workers.emplace_back([&, worker_index]() {
            auto& client = clients[worker_index];
            while (running_) {
                const auto task_index = next_task.fetch_add(1);
                if (task_index >= tasks.size()) break;
                process_asset(tasks[task_index], client);
            }
        });
    }
    for (auto& worker : workers) worker.join();

    const auto final_completed = completed_count.load();
    const auto final_failed = failed_count.load();
    const bool interrupted = !running_;
    const auto state = (final_failed == 0 && !interrupted) ? "completed" : "partial";
    const std::string message = interrupted ? "service shutdown interrupted the sync; completed items will be skipped on restart"
        : (final_failed == 0 ? "daily bars saved" : "some requests or DuckDB writes failed; failed instruments will be retried");
    market_store_->update_history_sync_run(trade_date, state, total, final_completed, final_failed, message);
    set_runtime(state, message, total, final_completed, final_failed);
    std::clog << "history_sync date=" << trade_date << " state=" << state << " total=" << total
              << " completed=" << final_completed << " failed=" << final_failed << std::endl;
}

void HttpServer::run_minute_backfill(const MinuteTargets& targets) {
    for (const auto& [symbol, dates] : targets) {
        if (!running_) break;
        const auto market = symbol.substr(7) == "SH" ? Market::kSH : Market::kSZ;
        const auto code = symbol.substr(0, 6);
        const auto category = Category::k5Minute;
        auto missing = dates;
        std::string error;
        try {
            auto check_local = [&]() {
                std::map<std::string, std::set<long long>> bars_by_date;
                for (unsigned offset = 0; running_ && offset <= 65535; offset += 800) {
                    const auto page = market_store_->get_klines(market, category, code, 800, offset);
                    for (const auto& bar : page) {
                        const auto day = trade_date_from_kline(bar);
                        if (missing.count(day)) bars_by_date[day].insert(bar.datetime);
                    }
                    if (page.size() < 800 || trade_date_from_kline(page.back()) < *missing.begin()) break;
                }
                for (const auto& [day, stamps] : bars_by_date) {
                    if (stamps.size() == 48) missing.erase(day);
                }
            };
            check_local();
            if (!missing.empty()) {
                for (unsigned offset = 0; running_ && offset <= 65535; offset += 800) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(500));
                    if (!running_) break;
                    if (!hq_request_gate_.acquire_for(std::chrono::seconds(5))) {
                        throw std::runtime_error("HQ request timed out");
                    }
                    std::vector<Kline> page;
                    {
                        struct Release {
                            RequestGate& gate;
                            ~Release() { gate.release(); }
                        } release{hq_request_gate_};
                        page = tdx_hq_api_->get_security_bars(category, market, code, offset, 800);
                    }
                    if (page.empty()) break;
                    std::vector<Kline> selected;
                    std::string oldest = "9999";
                    for (const auto& bar : page) {
                        auto day = trade_date_from_kline(bar);
                        if (day.empty()) continue;
                        oldest = std::min(oldest, day);
                        if (missing.count(day)) selected.push_back(bar);
                    }
                    if (!selected.empty() && !market_store_->save_klines(market, category, code, selected)) {
                        throw std::runtime_error("DuckDB write failed");
                    }
                    if (page.size() < 800 || oldest < *missing.begin()) break;
                }
                check_local();
            }
        } catch (const std::exception& e) {
            error = e.what();
        }
        std::lock_guard<std::mutex> lock(minute_backfill_mutex_);
        auto& status = minute_backfill_status_;
        status["processed"] = status["processed"].get<unsigned>() + 1;
        status["covered_pairs"] = status["covered_pairs"].get<unsigned>() + dates.size() - missing.size();
        for (const auto& date : missing) {
            status["unverified"].push_back({{"stock_code", symbol}, {"date", date}});
        }
        if (!error.empty()) status["errors"].push_back({{"stock_code", symbol}, {"message", error}});
    }
    std::lock_guard<std::mutex> lock(minute_backfill_mutex_);
    minute_backfill_status_["state"] = !running_ ? "interrupted" :
        (minute_backfill_status_["unverified"].empty() ? "completed" : "partial");
}

void HttpServer::setup_routes() {
    server_->Get("/api/history-sync/5m/status", [this](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lock(minute_backfill_mutex_);
        res.set_content(minute_backfill_status_.dump(), "application/json");
    });
    server_->Post("/api/history-sync/5m/backfill", [this](const httplib::Request& req, httplib::Response& res) {
        MinuteTargets targets;
        std::size_t count = 0;
        try {
            if (req.body.size() > 2000000) throw std::invalid_argument("Manifest exceeds 2 MB");
            const auto body = nlohmann::json::parse(req.body);
            for (const auto* key : {"empty_entry_tapes", "missing_exit_tapes"}) {
                const auto& items = body.at(key);
                if (!items.is_array()) throw std::invalid_argument("Expected an array");
                for (const auto& item : items) {
                    const auto symbol = item.at("stock_code").get<std::string>();
                    const auto day = item.at("date").get<std::string>();
                    if (symbol.size() != 9 || symbol.substr(0, 6).find_first_not_of("0123456789") != std::string::npos ||
                        (symbol.substr(6) != ".SH" && symbol.substr(6) != ".SZ") || !valid_iso_date(day)) {
                        throw std::invalid_argument("Invalid stock code or date");
                    }
                    count += targets[symbol].insert(day).second;
                }
            }
            if (count == 0 || count > 10000) throw std::invalid_argument("Expected 1 to 10000 distinct targets");
        } catch (const std::exception& e) {
            res.status = 400;
            res.set_content(nlohmann::json{{"error", e.what()}}.dump(), "application/json");
            return;
        }
        std::lock_guard<std::mutex> lock(minute_backfill_mutex_);
        if (!running_ || !market_store_ || !market_store_->available()) {
            res.status = 503;
            res.set_content(R"({"error":"storage_unavailable"})", "application/json");
            return;
        }
        if (minute_backfill_status_["state"] == "running") {
            res.status = 409;
        } else {
            if (minute_backfill_thread_.joinable()) minute_backfill_thread_.join();
            minute_backfill_status_ = {{"state", "running"}, {"symbols", targets.size()},
                {"target_pairs", count}, {"processed", 0}, {"covered_pairs", 0},
                {"unverified", nlohmann::json::array()}, {"errors", nlohmann::json::array()}};
            try {
                minute_backfill_thread_ = std::thread([this, targets = std::move(targets)] {
                    run_minute_backfill(targets);
                });
                res.status = 202;
            } catch (const std::system_error&) {
                minute_backfill_status_["state"] = "failed";
                res.status = 503;
            }
        }
        res.set_content(minute_backfill_status_.dump(), "application/json");
    });
    const auto register_gated_get = [this](RequestGate& gate, const char* upstream,
                                            const char* path, httplib::Server::Handler handler,
                                            std::function<bool(const httplib::Request&,
                                                               httplib::Response&)> fast_path) {
        auto* gate_ptr = &gate;
        server_->Get(path, [gate_ptr, upstream, handler = std::move(handler),
                            fast_path = std::move(fast_path)](
                                  const httplib::Request& req, httplib::Response& res) {
            if (fast_path && fast_path(req, res)) return;

            const auto started = std::chrono::steady_clock::now();
            if (!gate_ptr->acquire_for(std::chrono::seconds(20))) {
                res.status = 503;
                res.set_header("Retry-After", "2");
                res.set_content(std::string("{\"error\":\"upstream_busy\",\"upstream\":\"") +
                                    upstream + "\"}",
                                "application/json");
                return;
            }
            struct GateRelease {
                RequestGate* gate;
                ~GateRelease() { gate->release(); }
            } release{gate_ptr};

            handler(req, res);
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count();
            if (elapsed >= 1000) {
                std::clog << "slow_http upstream=" << upstream << " path=" << req.path
                          << " client=" << req.remote_addr
                          << " ua=" << req.get_header_value("User-Agent")
                          << " elapsed_ms=" << elapsed << " status=" << res.status << std::endl;
            }
        });
    };
    const auto register_hq_get = [this, &register_gated_get](
                                     const char* path, httplib::Server::Handler handler) {
        register_gated_get(hq_request_gate_, "hq", path, std::move(handler), {});
    };
    const auto register_exhq_get = [this, &register_gated_get](
                                       const char* path, httplib::Server::Handler handler) {
        register_gated_get(exhq_request_gate_, "exhq", path, std::move(handler), {});
    };

    const auto serve_test_page = [](const httplib::Request&, httplib::Response& res) {
        for (const auto& path : {std::string("web/index.html"), std::string("../web/index.html")}) {
            std::ifstream page(path, std::ios::binary);
            if (!page) continue;
            std::ostringstream content;
            content << page.rdbuf();
            res.set_content(content.str(), "text/html; charset=utf-8");
            return;
        }
        res.status = 404;
        res.set_content("Test page was not found. Reconfigure and rebuild the project.", "text/plain; charset=utf-8");
    };
    server_->Get("/", serve_test_page);
    server_->Get("/test", serve_test_page);

    register_hq_get("/api/securities/count", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_security_count(req, res);
    });
    server_->Get("/api/local/securities/count", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_security_count(req, res, true);
    });

    server_->Get("/api/local/klines", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_local_klines(req, res, false);
    });

    server_->Get("/api/local/index/klines", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_local_klines(req, res, true);
    });
    server_->Get("/api/local/kdata", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_local_k_data(req, res);
    });

    server_->Get("/api/storage/status", [this](const httplib::Request&, httplib::Response& res) {
        nlohmann::json status = {{"backend", "duckdb"}, {"available", market_store_ && market_store_->available()}};
        res.set_content(status.dump(), "application/json");
    });
    const auto history_sync_status = [this]() {
        const auto config = Config::get_instance();
        nlohmann::json runtime;
        bool manual_backfill_pending = false;
        {
            std::lock_guard<std::mutex> lock(history_sync_control_mutex_);
            manual_backfill_pending = history_sync_manual_backfill_pending_;
        }
        {
            std::lock_guard<std::mutex> lock(history_sync_status_mutex_);
            runtime = {{"state", history_sync_runtime_state_},
                {"message", history_sync_runtime_message_}, {"trade_date", history_sync_runtime_date_},
                {"total", history_sync_runtime_total_}, {"completed", history_sync_runtime_completed_},
                {"failed", history_sync_runtime_failed_},
                {"active_upstreams", history_sync_runtime_upstreams_},
                {"manual_backfill_pending", manual_backfill_pending}};
        }
        return nlohmann::json{
            {"enabled", config->history_sync_enabled},
            {"close_time", std::to_string(config->history_sync_close_hour) + ":" +
                (config->history_sync_close_minute < 10 ? "0" : "") + std::to_string(config->history_sync_close_minute)},
            {"initial_daily_bars", config->history_sync_initial_daily_bars},
            {"request_interval_ms", config->history_sync_request_interval_ms},
            {"retry_interval_minutes", config->history_sync_retry_interval_minutes},
            {"connected", hq_connected_.load()},
            {"runtime", runtime},
            {"last_run", market_store_ ? market_store_->get_history_sync_status() : nlohmann::json{{"available", false}}}
        };
    };
    server_->Get("/api/storage/inventory", [this, history_sync_status](const httplib::Request&, httplib::Response& res) {
        auto inventory = market_store_ ? market_store_->get_data_inventory() : nlohmann::json::object();
        inventory["backend"] = "duckdb";
        inventory["available"] = market_store_ && market_store_->available();
        inventory["database_path"] = Config::get_instance()->database_path;
        inventory["history_sync"] = history_sync_status();
        res.set_content(inventory.dump(), "application/json");
    });
    server_->Get("/api/history-sync/status", [history_sync_status](const httplib::Request&, httplib::Response& res) {
        res.set_content(history_sync_status().dump(), "application/json");
    });
    server_->Post("/api/history-sync/backfill", [this](const httplib::Request&, httplib::Response& res) {
        const auto* config = Config::get_instance();
        if (!running_ || !config->history_sync_enabled || !market_store_ ||
            !market_store_->available() || !history_sync_thread_.joinable()) {
            res.status = 503;
            res.set_content("{\"error\":\"history sync or DuckDB is unavailable\"}", "application/json");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(history_sync_control_mutex_);
            if (history_sync_run_active_ || history_sync_manual_backfill_pending_) {
                res.status = 409;
                res.set_content("{\"error\":\"history sync is already running or queued\"}", "application/json");
                return;
            }
            history_sync_manual_backfill_pending_ = true;
        }
        res.status = 202;
        res.set_content(nlohmann::json{
            {"accepted", true},
            {"daily_bars", config->history_sync_initial_daily_bars},
            {"message", "one-year backfill queued; it will start after market close on a weekday"}
        }.dump(), "application/json");
    });
    register_exhq_get("/api/exhq/markets", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 0);
    });
    register_exhq_get("/api/exhq/instruments/count", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 1);
    });
    register_exhq_get("/api/exhq/instruments", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 2);
    });
    server_->Get("/api/local/exhq/markets", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 3);
    });
    server_->Get("/api/local/exhq/instruments/count", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 4);
    });
    server_->Get("/api/local/exhq/instruments", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 5);
    });
    register_exhq_get("/api/exhq/quote", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 6);
    });
    register_exhq_get("/api/exhq/quote-list", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 7);
    });
    register_exhq_get("/api/exhq/bars", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 8);
    });
    register_exhq_get("/api/exhq/bars/range", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 9);
    });
    register_exhq_get("/api/exhq/minute", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 10);
    });
    register_exhq_get("/api/exhq/history/minute", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 11);
    });
    register_exhq_get("/api/exhq/transactions", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 12);
    });
    register_exhq_get("/api/exhq/history/transactions", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 13);
    });
    server_->Get("/api/local/exhq/quote", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 14);
    });
    server_->Get("/api/local/exhq/quote-list", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 15);
    });
    server_->Get("/api/local/exhq/bars", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 16);
    });
    server_->Get("/api/local/exhq/bars/range", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 17);
    });
    server_->Get("/api/local/exhq/minute", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 18);
    });
    server_->Get("/api/local/exhq/history/minute", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 19);
    });
    server_->Get("/api/local/exhq/transactions", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 20);
    });
    server_->Get("/api/local/exhq/history/transactions", [this](const httplib::Request& req, httplib::Response& res) {
        handle_exhq(req, res, 21);
    });

    register_hq_get("/api/minute", [this](const httplib::Request& req, httplib::Response& res) {
        handle_intraday_data(req, res, 0);
    });
    register_hq_get("/api/history/minute", [this](const httplib::Request& req, httplib::Response& res) {
        handle_intraday_data(req, res, 1);
    });
    register_hq_get("/api/transactions", [this](const httplib::Request& req, httplib::Response& res) {
        handle_intraday_data(req, res, 2);
    });
    register_hq_get("/api/history/transactions", [this](const httplib::Request& req, httplib::Response& res) {
        handle_intraday_data(req, res, 3);
    });
    register_hq_get("/api/company/category", [this](const httplib::Request& req, httplib::Response& res) {
        handle_company_info(req, res, false, false);
    });
    register_hq_get("/api/company/content", [this](const httplib::Request& req, httplib::Response& res) {
        handle_company_info(req, res, true, false);
    });
    server_->Get("/api/local/company/category", [this](const httplib::Request& req, httplib::Response& res) {
        handle_company_info(req, res, false, true);
    });
    server_->Get("/api/local/company/content", [this](const httplib::Request& req, httplib::Response& res) {
        handle_company_info(req, res, true, true);
    });
    register_hq_get("/api/xdxr", [this](const httplib::Request& req, httplib::Response& res) {
        handle_xdxr_info(req, res, false);
    });
    server_->Get("/api/local/xdxr", [this](const httplib::Request& req, httplib::Response& res) {
        handle_xdxr_info(req, res, true);
    });
    server_->Get("/api/local/minute", [this](const httplib::Request& req, httplib::Response& res) {
        handle_local_intraday_data(req, res, 0);
    });
    server_->Get("/api/local/history/minute", [this](const httplib::Request& req, httplib::Response& res) {
        handle_local_intraday_data(req, res, 1);
    });
    server_->Get("/api/local/transactions", [this](const httplib::Request& req, httplib::Response& res) {
        handle_local_intraday_data(req, res, 2);
    });
    server_->Get("/api/local/history/transactions", [this](const httplib::Request& req, httplib::Response& res) {
        handle_local_intraday_data(req, res, 3);
    });

    register_hq_get("/api/snapshots", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_snapshots(req, res);
    });
    server_->Get("/api/local/snapshots", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_snapshots(req, res, true);
    });
    register_hq_get("/api/block/meta", [this](const httplib::Request& req, httplib::Response& res) {
        handle_block_info(req, res, 0, false);
    });
    register_hq_get("/api/block/content", [this](const httplib::Request& req, httplib::Response& res) {
        handle_block_info(req, res, 1, false);
    });
    register_hq_get("/api/block/parsed", [this](const httplib::Request& req, httplib::Response& res) {
        handle_block_info(req, res, 2, false);
    });
    server_->Get("/api/local/block/meta", [this](const httplib::Request& req, httplib::Response& res) {
        handle_block_info(req, res, 0, true);
    });
    server_->Get("/api/local/block/content", [this](const httplib::Request& req, httplib::Response& res) {
        handle_block_info(req, res, 1, true);
    });
    server_->Get("/api/local/block/parsed", [this](const httplib::Request& req, httplib::Response& res) {
        handle_block_info(req, res, 2, true);
    });

    register_hq_get("/api/securities", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_security_list(req, res);
    });
    server_->Get("/api/local/securities", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_security_list(req, res, true);
    });

    register_gated_get(hq_request_gate_, "hq", "/api/klines",
                       [this](const httplib::Request& req, httplib::Response& res) {
                           handle_get_klines(req, res, false);
                       },
                       [this](const httplib::Request& req, httplib::Response& res) {
                           return try_serve_cached_klines(req, res, false);
                       });

    register_gated_get(hq_request_gate_, "hq", "/api/index/klines",
                       [this](const httplib::Request& req, httplib::Response& res) {
                           handle_get_klines(req, res, true);
                       },
                       [this](const httplib::Request& req, httplib::Response& res) {
                           return try_serve_cached_klines(req, res, true);
                       });
    register_hq_get("/api/kdata", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_k_data(req, res);
    });

    register_hq_get("/api/finance", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_finance_info(req, res, false);
    });
    server_->Get("/api/local/finance", [this](const httplib::Request& req, httplib::Response& res) {
        handle_get_finance_info(req, res, true);
    });

    server_->Get("/health", [](const httplib::Request& req, httplib::Response& res) {
        res.set_content("{\"status\":\"ok\"}", "application/json");
    });
}

void HttpServer::handle_get_security_count(const httplib::Request& req, httplib::Response& res, bool local) {
    if (local && (!market_store_ || !market_store_->available())) {
        res.status = 503;
        res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
        return;
    }
    int market_value = static_cast<int>(Market::kSH);
    if (req.has_param("market")) {
        const auto& value = req.get_param_value("market");
        if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos) {
            res.status = 400;
            res.set_content("{\"error\":\"market must be 0 (SZ) or 1 (SH)\"}", "application/json");
            return;
        }
        market_value = std::atoi(value.c_str());
    }
    if (market_value < static_cast<int>(Market::kSZ) || market_value > static_cast<int>(Market::kSH)) {
        res.status = 400;
        res.set_content("{\"error\":\"market must be 0 (SZ) or 1 (SH)\"}", "application/json");
        return;
    }

    const auto market = static_cast<Market>(market_value);
    const auto count = local ? market_store_->get_security_count(market) : tdx_hq_api_->get_security_count(market);
    nlohmann::json result = {{"market", market_value}, {"count", count}};
    res.set_content(result.dump(), "application/json");
}

void HttpServer::handle_get_local_klines(const httplib::Request& req, httplib::Response& res, bool index_bars) {
    if (!market_store_ || !market_store_->available()) {
        res.status = 503;
        res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
        return;
    }
    if (!req.has_param("code") || req.get_param_value("code").empty()) {
        res.status = 400;
        res.set_content("{\"error\":\"code parameter is required\"}", "application/json");
        return;
    }
    auto parse_uint = [&](const char* key, int fallback, int maximum, int& value) {
        value = fallback;
        if (!req.has_param(key)) return true;
        const auto& text = req.get_param_value(key);
        if (text.empty() || text.size() > 5 || text.find_first_not_of("0123456789") != std::string::npos) return false;
        value = std::atoi(text.c_str());
        return value <= maximum;
    };
    int market = 0, category = 4, start = 0, count = 100;
    if (!parse_uint("market", 0, 1, market) || !parse_uint("cat", 4, 11, category) ||
        !parse_uint("start", 0, 65535, start) || !parse_uint("count", 100, 800, count) || count == 0) {
        res.status = 400;
        res.set_content("{\"error\":\"invalid market, cat, start, or count\"}", "application/json");
        return;
    }
    auto klines = index_bars
        ? market_store_->get_index_klines(static_cast<Market>(market), static_cast<Category>(category),
                                          req.get_param_value("code"), static_cast<uint32_t>(count),
                                          static_cast<uint32_t>(start))
        : market_store_->get_klines(static_cast<Market>(market), static_cast<Category>(category),
                                    req.get_param_value("code"), static_cast<uint32_t>(count),
                                    static_cast<uint32_t>(start));
    nlohmann::json result = nlohmann::json::array();
    for (const auto& kline : klines) result.push_back(kline);
    res.set_content(result.dump(), "application/json");
}

void HttpServer::handle_get_local_k_data(const httplib::Request& req, httplib::Response& res) {
    if (!market_store_ || !market_store_->available()) {
        res.status = 503;
        res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
        return;
    }
    if (!req.has_param("code") || req.get_param_value("code").empty() ||
        !req.has_param("start_date") || !req.has_param("end_date")) {
        res.status = 400;
        res.set_content("{\"error\":\"code, start_date, and end_date are required\"}", "application/json");
        return;
    }
    auto parse_date = [](std::string value, std::uint32_t& date) {
        value.erase(std::remove(value.begin(), value.end(), '-'), value.end());
        if (value.size() != 8 || value.find_first_not_of("0123456789") != std::string::npos) return false;
        const auto year = std::atoi(value.substr(0, 4).c_str());
        const auto month = std::atoi(value.substr(4, 2).c_str());
        const auto day = std::atoi(value.substr(6, 2).c_str());
        if (year < 1900 || month < 1 || month > 12 || day < 1 || day > 31) return false;
        date = static_cast<std::uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
        return true;
    };
    int market = 0;
    if (req.has_param("market")) {
        const auto& value = req.get_param_value("market");
        if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos ||
            (market = std::atoi(value.c_str())) < 0 || market > 1) {
            res.status = 400;
            res.set_content("{\"error\":\"market must be 0 or 1\"}", "application/json");
            return;
        }
    }
    std::uint32_t start_date = 0, end_date = 0;
    if (!parse_date(req.get_param_value("start_date"), start_date) ||
        !parse_date(req.get_param_value("end_date"), end_date) || start_date > end_date) {
        res.status = 400;
        res.set_content("{\"error\":\"dates must be YYYY-MM-DD (or YYYYMMDD) and start_date <= end_date\"}",
                        "application/json");
        return;
    }
    const auto records = market_store_->get_daily_klines(static_cast<Market>(market),
                                                         req.get_param_value("code"), start_date, end_date);
    nlohmann::json result = nlohmann::json::array();
    for (const auto& record : records) result.push_back(record);
    res.set_content(result.dump(), "application/json");
}

void HttpServer::handle_intraday_data(const httplib::Request& req, httplib::Response& res, int kind) {
    auto parse_uint = [&](const char* key, unsigned int fallback, unsigned int maximum, unsigned int& value) {
        value = fallback;
        if (!req.has_param(key)) return true;
        const auto& text = req.get_param_value(key);
        if (text.empty() || text.size() > 8 || text.find_first_not_of("0123456789") != std::string::npos) return false;
        value = static_cast<unsigned int>(std::strtoul(text.c_str(), nullptr, 10));
        return value <= maximum;
    };
    if (!req.has_param("code") || req.get_param_value("code").empty()) {
        res.status = 400;
        res.set_content("{\"error\":\"code parameter is required\"}", "application/json");
        return;
    }
    unsigned int market = 0, date = 0, start = 0, count = 100;
    const bool needs_date = kind == 1 || kind == 3;
    const bool needs_page = kind >= 2;
    if (!parse_uint("market", 0, 1, market) || (needs_date && !parse_uint("date", 0, 99999999, date)) ||
        (needs_page && (!parse_uint("start", 0, 65535, start) || !parse_uint("count", 100, 1800, count) || count == 0))) {
        res.status = 400;
        res.set_content("{\"error\":\"invalid market, date, start, or count\"}", "application/json");
        return;
    }
    const auto m = static_cast<Market>(market);
    const auto& code = req.get_param_value("code");
    nlohmann::json result;
    if (kind == 0 || kind == 1) {
        auto records = kind == 0 ? tdx_hq_api_->get_minute_time_data(m, code)
                                 : tdx_hq_api_->get_history_minute_time_data(m, code, date);
        if (market_store_) market_store_->save_minute_data(m, code, kind == 0 ? 0 : date, records);
        result = records;
    } else if (kind == 2) {
        auto records = tdx_hq_api_->get_transaction_data(m, code, static_cast<unsigned short>(start), static_cast<unsigned short>(count));
        if (market_store_) market_store_->save_transactions(m, code, 0, start, records);
        result = records;
    } else {
        auto records = tdx_hq_api_->get_history_transaction_data(m, code, static_cast<unsigned short>(start), static_cast<unsigned short>(count), date);
        if (market_store_) {
            std::vector<TickRecord> stored;
            stored.reserve(records.size());
            for (const auto& record : records) stored.push_back({record.time, record.price, record.vol, 0, record.buyorsell});
            market_store_->save_transactions(m, code, date, start, stored);
        }
        result = records;
    }
    res.set_content(result.dump(), "application/json");
}

void HttpServer::handle_local_intraday_data(const httplib::Request& req, httplib::Response& res, int kind) {
    if (!market_store_ || !market_store_->available()) {
        res.status = 503;
        res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
        return;
    }
    if (!req.has_param("code") || req.get_param_value("code").empty()) {
        res.status = 400;
        res.set_content("{\"error\":\"code parameter is required\"}", "application/json");
        return;
    }
    auto parse_uint = [&](const char* key, unsigned int fallback, unsigned int maximum, unsigned int& value) {
        value = fallback;
        if (!req.has_param(key)) return true;
        const auto& text = req.get_param_value(key);
        if (text.empty() || text.size() > 8 || text.find_first_not_of("0123456789") != std::string::npos) return false;
        value = static_cast<unsigned int>(std::strtoul(text.c_str(), nullptr, 10));
        return value <= maximum;
    };
    unsigned int market = 0, date = 0, start = 0, count = 100;
    const bool historical = kind == 1 || kind == 3;
    const bool transactions = kind >= 2;
    if (!parse_uint("market", 0, 1, market) ||
        (historical && !parse_uint("date", 0, 99999999, date)) ||
        (transactions && (!parse_uint("start", 0, 65535, start) || !parse_uint("count", 100, 1800, count) || count == 0))) {
        res.status = 400;
        res.set_content("{\"error\":\"invalid market, date, start, or count\"}", "application/json");
        return;
    }
    const auto m = static_cast<Market>(market);
    const auto& code = req.get_param_value("code");
    nlohmann::json result;
    if (!transactions) {
        result = market_store_->get_minute_data(m, code, historical ? date : 0, 1000, start);
    } else {
        auto records = market_store_->get_transactions(m, code, historical ? date : 0, count, start);
        if (historical) {
            std::vector<HistoryTickRecord> history;
            history.reserve(records.size());
            for (const auto& item : records) history.push_back({item.time, item.price, item.vol, item.buyorsell});
            result = history;
        } else {
            result = records;
        }
    }
    res.set_content(result.dump(), "application/json");
}

void HttpServer::handle_company_info(const httplib::Request& req, httplib::Response& res, bool content, bool local) {
    auto parse_uint = [&](const char* key, unsigned int fallback, unsigned int maximum, unsigned int& value) {
        value = fallback;
        if (!req.has_param(key)) return true;
        const auto& text = req.get_param_value(key);
        if (text.empty() || text.size() > 10 || text.find_first_not_of("0123456789") != std::string::npos) return false;
        value = static_cast<unsigned int>(std::strtoul(text.c_str(), nullptr, 10));
        return value <= maximum;
    };
    if (!req.has_param("code") || req.get_param_value("code").empty() ||
        (content && (!req.has_param("filename") || req.get_param_value("filename").empty()))) {
        res.status = 400;
        res.set_content("{\"error\":\"code and filename (for content) are required\"}", "application/json");
        return;
    }
    unsigned int market = 0, start = 0, length = 0;
    if (!parse_uint("market", 0, 1, market) ||
        (content && (!parse_uint("start", 0, 4294967295U, start) || !parse_uint("length", 0, 1048576, length) || length == 0))) {
        res.status = 400;
        res.set_content("{\"error\":\"invalid market, start, or length\"}", "application/json");
        return;
    }
    const auto m = static_cast<Market>(market);
    const auto& code = req.get_param_value("code");
    if (content) {
        const auto& filename = req.get_param_value("filename");
        if (filename.size() > 80 || filename.find("..") != std::string::npos || filename.find('/') != std::string::npos || filename.find('\\') != std::string::npos) {
            res.status = 400;
            res.set_content("{\"error\":\"invalid company filename\"}", "application/json");
            return;
        }
        std::string value;
        if (local) {
            if (!market_store_ || !market_store_->available()) {
                res.status = 503;
                res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
                return;
            }
            value = market_store_->get_company_info_content(m, code, filename, start, length);
        } else {
            value = tdx_hq_api_->get_company_info_content(m, code, filename, start, length);
            if (market_store_) market_store_->save_company_info_content(m, code, filename, start, length, value);
        }
        if (local && value.empty()) {
            res.status = 404;
            res.set_content("{\"error\":\"company content not found in local store\"}", "application/json");
            return;
        }
        res.set_content(value, "text/plain; charset=utf-8");
    } else {
        nlohmann::json result;
        if (local) {
            if (!market_store_ || !market_store_->available()) {
                res.status = 503;
                res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
                return;
            }
            result = market_store_->get_company_info_category(m, code);
        } else {
            auto files = tdx_hq_api_->get_company_info_category(m, code);
            if (market_store_) market_store_->save_company_info_category(m, code, files);
            result = files;
        }
        res.set_content(result.dump(), "application/json");
    }
}

void HttpServer::handle_xdxr_info(const httplib::Request& req, httplib::Response& res, bool local) {
    if (!req.has_param("code") || req.get_param_value("code").empty()) {
        res.status = 400;
        res.set_content("{\"error\":\"code parameter is required\"}", "application/json");
        return;
    }
    unsigned int market = 0;
    if (req.has_param("market")) {
        const auto& value = req.get_param_value("market");
        if (value.empty() || value.size() > 1 || value.find_first_not_of("01") != std::string::npos) {
            res.status = 400;
            res.set_content("{\"error\":\"market must be 0 or 1\"}", "application/json");
            return;
        }
        market = static_cast<unsigned int>(std::atoi(value.c_str()));
    }
    const auto m = static_cast<Market>(market);
    const auto& code = req.get_param_value("code");
    std::vector<XdxrRecord> records;
    if (local) {
        if (!market_store_ || !market_store_->available()) {
            res.status = 503;
            res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
            return;
        }
        records = market_store_->get_xdxr_info(m, code);
    } else {
        records = tdx_hq_api_->get_xdxr_info(m, code);
        if (market_store_) market_store_->save_xdxr_info(m, code, records);
    }
    nlohmann::json result = records;
    res.set_content(result.dump(), "application/json");
}

void HttpServer::handle_exhq(const httplib::Request& req, httplib::Response& res, int kind) {
    const bool local = (kind >= 3 && kind <= 5) || kind >= 14;
    if (local && (!market_store_ || !market_store_->available())) {
        res.status = 503;
        res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
        return;
    }
    if (!local && (!tdx_ex_hq_api_ || !tdx_ex_hq_api_->connected())) {
        res.status = 503;
        res.set_content("{\"error\":\"ExHq client is unavailable\"}", "application/json");
        return;
    }
    if (kind == 0 || kind == 3) {
        if (local) {
            nlohmann::json result = market_store_->get_ex_markets();
            res.set_content(result.dump(), "application/json");
            return;
        }
        const auto markets = tdx_ex_hq_api_->get_markets();
        if (market_store_) market_store_->save_ex_markets(markets);
        nlohmann::json result = markets;
        res.set_content(result.dump(), "application/json");
        return;
    }
    if (kind == 1 || kind == 4) {
        if (local) {
            res.set_content(std::to_string(market_store_->get_ex_instrument_count()), "application/json");
            return;
        }
        res.set_content(std::to_string(tdx_ex_hq_api_->get_instrument_count()), "application/json");
        return;
    }
    if (kind == 2 || kind == 5) {
        auto parse_uint = [&](const char* key, unsigned int fallback, unsigned int maximum, unsigned int& value) {
            value = fallback;
            if (!req.has_param(key)) return true;
            const auto& text = req.get_param_value(key);
            if (text.empty() || text.size() > 10 || text.find_first_not_of("0123456789") != std::string::npos) return false;
            value = static_cast<unsigned int>(std::strtoul(text.c_str(), nullptr, 10));
            return value <= maximum;
        };
        unsigned int start = 0, count = 100;
        if (!parse_uint("start", 0, 4294967295U, start) || !parse_uint("count", 100, 1000, count) || count == 0) {
            res.status = 400;
            res.set_content("{\"error\":\"invalid instrument start/count\"}", "application/json");
            return;
        }
        if (local) {
            nlohmann::json result = market_store_->get_ex_instruments(count, start);
            res.set_content(result.dump(), "application/json");
            return;
        }
        auto instruments = tdx_ex_hq_api_->get_instrument_info(start, static_cast<unsigned short>(count));
        market_store_->save_ex_instruments(instruments);
        nlohmann::json result = instruments;
        res.set_content(result.dump(), "application/json");
        return;
    }

    const int operation = local ? kind - 8 : kind;
    auto parse_uint = [&](const char* key, unsigned int fallback, unsigned int maximum, unsigned int& value) {
        value = fallback;
        if (!req.has_param(key)) return true;
        const auto& text = req.get_param_value(key);
        if (text.empty() || text.size() > 10 || text.find_first_not_of("0123456789") != std::string::npos) return false;
        value = static_cast<unsigned int>(std::strtoul(text.c_str(), nullptr, 10));
        return value <= maximum;
    };
    unsigned int market = 0, category = 0, start = 0, count = 0, date = 0, start_date = 0, end_date = 0;
    const bool quote_list = operation == 7;
    const bool bars = operation == 8;
    const bool range = operation == 9;
    const bool history_minute = operation == 11;
    const bool live_transactions = operation == 12;
    const bool history_transactions = operation == 13;
    const bool has_code = operation != 7;
    const bool paged = quote_list || bars || live_transactions || history_transactions;
    const bool needs_date = history_minute || history_transactions;
    if (!parse_uint("market", 0, 255, market) || !req.has_param("market") ||
        (has_code && (!req.has_param("code") || req.get_param_value("code").empty())) ||
        (quote_list && (!req.has_param("category") || !parse_uint("category", 0, 255, category))) ||
        (bars && (!req.has_param("category") || !parse_uint("category", 0, 11, category))) ||
        (paged && (!parse_uint("start", 0, (bars ? 4294967295U : (operation == 7 ? 65535U : 2147483647U)), start) ||
                   !parse_uint("count", operation == 7 ? 80 : (bars ? 700 : 1800),
                               operation == 7 ? 1000 : (bars ? 800 : 1800), count) || count == 0)) ||
        (needs_date && (!req.has_param("date") || !parse_uint("date", 0, 99999999, date))) ||
        (range && (!parse_uint("start_date", 0, 99999999, start_date) ||
                   !parse_uint("end_date", 0, 99999999, end_date) || start_date > end_date ||
                   start_date < 19000101 || start_date % 100 == 0 || start_date % 100 > 31 ||
                   (start_date / 100) % 100 == 0 || (start_date / 100) % 100 > 12 ||
                   end_date < 19000101 || end_date % 100 == 0 || end_date % 100 > 31 ||
                   (end_date / 100) % 100 == 0 || (end_date / 100) % 100 > 12))) {
        res.status = 400;
        res.set_content("{\"error\":\"invalid ExHq market, code, category, date, or paging parameters\"}",
                        "application/json");
        return;
    }
    if ((quote_list && category != 2 && category != 3) ||
        (needs_date && (date < 19000101 || date % 100 < 1 || date % 100 > 31 ||
                        (date / 100) % 100 < 1 || (date / 100) % 100 > 12))) {
        res.status = 400;
        res.set_content("{\"error\":\"date must be a valid YYYYMMDD value\"}", "application/json");
        return;
    }
    const auto code = has_code ? req.get_param_value("code") : std::to_string(category);
    std::string cache_kind;
    std::uint32_t cache_date = 0;
    if (operation == 6) cache_kind = "quote";
    else if (quote_list) cache_kind = "quote-list-" + std::to_string(category);
    else if (bars) cache_kind = "bars-" + std::to_string(category);
    else if (range) { cache_kind = "bars-range-" + std::to_string(end_date); cache_date = start_date; }
    else if (operation == 10) cache_kind = "minute";
    else if (history_minute) { cache_kind = "history-minute"; cache_date = date; }
    else if (live_transactions) cache_kind = "transactions";
    else if (history_transactions) { cache_kind = "history-transactions"; cache_date = date; }
    else { res.status = 404; return; }

    if (local) {
        const auto records = market_store_->get_ex_data(cache_kind, static_cast<unsigned char>(market), code,
            cache_date, paged ? count : 10000, paged ? start : 0);
        nlohmann::json result = nlohmann::json::array();
        for (const auto& record : records) result.push_back(record);
        res.set_content(result.dump(), "application/json");
        return;
    }

    nlohmann::json result = nlohmann::json::array();
    const auto market_id = static_cast<unsigned char>(market);
    if (operation == 6) result = tdx_ex_hq_api_->get_instrument_quote(market_id, code);
    else if (quote_list) result = tdx_ex_hq_api_->get_instrument_quote_list(market_id,
        static_cast<unsigned char>(category), static_cast<unsigned short>(start), static_cast<unsigned short>(count));
    else if (bars) result = tdx_ex_hq_api_->get_instrument_bars(static_cast<unsigned char>(category), market_id,
        code, start, static_cast<unsigned short>(count));
    else if (range) result = tdx_ex_hq_api_->get_history_instrument_bars_range(market_id, code, start_date, end_date);
    else if (operation == 10) result = tdx_ex_hq_api_->get_minute_time_data(market_id, code);
    else if (history_minute) result = tdx_ex_hq_api_->get_history_minute_time_data(market_id, code, date);
    else if (live_transactions) result = tdx_ex_hq_api_->get_transaction_data(market_id, code,
        static_cast<std::int32_t>(start), static_cast<unsigned short>(count));
    else if (history_transactions) result = tdx_ex_hq_api_->get_history_transaction_data(market_id, code,
        date, static_cast<std::int32_t>(start), static_cast<unsigned short>(count));
    market_store_->save_ex_data(cache_kind, market_id, code, cache_date, range ? 0 : start, result);
    res.set_content(result.dump(), "application/json");
}

void HttpServer::handle_block_info(const httplib::Request& req, httplib::Response& res,
                                   int operation, bool local) {
    if (local && (!market_store_ || !market_store_->available())) {
        res.status = 503;
        res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
        return;
    }
    if (!local && (!tdx_hq_api_)) {
        res.status = 503;
        res.set_content("{\"error\":\"HQ client is unavailable\"}", "application/json");
        return;
    }
    if (!req.has_param("blockfile")) {
        res.status = 400;
        res.set_content("{\"error\":\"blockfile is required\"}", "application/json");
        return;
    }
    const auto filename = req.get_param_value("blockfile");
    if (filename.empty() || filename.size() > 100 ||
        filename.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != std::string::npos) {
        res.status = 400;
        res.set_content("{\"error\":\"invalid blockfile name\"}", "application/json");
        return;
    }
    if (local) {
        const auto meta = market_store_->get_block_info_meta(filename);
        if (meta.size == 0) {
            res.status = 404;
            res.set_content("{\"error\":\"block file is not cached\"}", "application/json");
            return;
        }
        if (operation == 0) {
            res.set_content(nlohmann::json(meta).dump(), "application/json");
        } else if (operation == 1) {
            unsigned int start = 0, length = 0;
            auto parse = [&](const char* key, unsigned int max, unsigned int& out) {
                if (!req.has_param(key)) return false;
                const auto& value = req.get_param_value(key);
                if (value.empty() || value.size() > 10 || value.find_first_not_of("0123456789") != std::string::npos) return false;
                out = static_cast<unsigned int>(std::strtoul(value.c_str(), nullptr, 10));
                return out <= max;
            };
            if (!parse("start", meta.size, start) || !parse("size", 1000000, length) || length == 0 ||
                static_cast<std::uint64_t>(start) + length > meta.size) {
                res.status = 400;
                res.set_content("{\"error\":\"invalid block content range\"}", "application/json");
                return;
            }
            res.set_content(market_store_->get_block_info_content(filename, start, length), "application/octet-stream");
        } else {
            nlohmann::json result = market_store_->get_block_constituents(filename);
            res.set_content(result.dump(), "application/json");
        }
        return;
    }

    if (operation == 0) {
        const auto meta = tdx_hq_api_->get_block_info_meta(filename);
        if (meta.size == 0) {
            res.status = 502;
            res.set_content("{\"error\":\"TDX server returned empty block metadata\"}", "application/json");
            return;
        }
        res.set_content(nlohmann::json(meta).dump(), "application/json");
        return;
    }
    const auto meta = tdx_hq_api_->get_block_info_meta(filename);
    if (meta.size == 0) {
        res.status = 502;
        res.set_content("{\"error\":\"TDX server returned empty block metadata\"}", "application/json");
        return;
    }
    if (operation == 1) {
        unsigned int start = 0, length = 0;
        auto parse = [&](const char* key, unsigned int max, unsigned int& out) {
            if (!req.has_param(key)) return false;
            const auto& value = req.get_param_value(key);
            if (value.empty() || value.size() > 10 || value.find_first_not_of("0123456789") != std::string::npos) return false;
            out = static_cast<unsigned int>(std::strtoul(value.c_str(), nullptr, 10));
            return out <= max;
        };
        if (!parse("start", meta.size, start) || !parse("size", 1000000, length) || length == 0 ||
            static_cast<std::uint64_t>(start) + length > meta.size) {
            res.status = 400;
            res.set_content("{\"error\":\"invalid block content range\"}", "application/json");
            return;
        }
        auto content = tdx_hq_api_->get_block_info(filename, start, length);
        if (content.size() > length) content.resize(length);
        res.set_content(content, "application/octet-stream");
        return;
    }
    constexpr std::uint32_t chunk_size = 0x7530;
    std::string content;
    content.reserve(meta.size);
    for (std::uint32_t offset = 0; offset < meta.size;) {
        const auto wanted = std::min(chunk_size, meta.size - offset);
        auto chunk = tdx_hq_api_->get_block_info(filename, offset, wanted);
        if (chunk.empty()) {
            res.status = 502;
            res.set_content("{\"error\":\"TDX server returned an incomplete block file\"}", "application/json");
            return;
        }
        if (chunk.size() > wanted) chunk.resize(wanted);
        content.append(chunk);
        offset += static_cast<std::uint32_t>(chunk.size());
    }
    if (content.size() != meta.size) {
        res.status = 502;
        res.set_content("{\"error\":\"incomplete block file\"}", "application/json");
        return;
    }
    const auto constituents = parse_block_info_file(content);
    if (!market_store_->save_block_file(filename, meta, content, constituents)) {
        res.status = 500;
        res.set_content("{\"error\":\"failed to cache block file\"}", "application/json");
        return;
    }
    nlohmann::json result = constituents;
    res.set_content(result.dump(), "application/json");
}

void HttpServer::handle_get_snapshots(const httplib::Request& req, httplib::Response& res, bool local) {
    if (local && (!market_store_ || !market_store_->available())) {
        res.status = 503;
        res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
        return;
    }
    vector<pair<string, Market>> stock_list;

    if (req.has_param("stocks")) {
        auto stocks_str = req.get_param_value("stocks");
        try {
            auto array = nlohmann::json::parse(stocks_str);
            if (!array.is_array()) {
                res.status = 400;
                res.set_content("{\"error\":\"stocks must be an array\"}", "application/json");
                return;
            }
            for (const auto& item : array) {
                if (!item.is_object() || !item.contains("code") || !item["code"].is_string()) {
                    res.status = 400;
                    res.set_content("{\"error\":\"each stock requires a string code\"}", "application/json");
                    return;
                }
                const auto code = item["code"].get<std::string>();
                int market_value = 0;
                if (item.contains("market")) {
                    const auto& market = item["market"];
                    if (market.is_number_integer()) market_value = market.get<int>();
                    else if (market.is_string()) {
                        const auto text = market.get<std::string>();
                        if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) {
                            res.status = 400;
                            res.set_content("{\"error\":\"market must be 0 (SZ) or 1 (SH)\"}", "application/json");
                            return;
                        }
                        market_value = std::atoi(text.c_str());
                    } else {
                        res.status = 400;
                        res.set_content("{\"error\":\"market must be 0 (SZ) or 1 (SH)\"}", "application/json");
                        return;
                    }
                }
                if (code.empty() || market_value < 0 || market_value > 1) {
                    res.status = 400;
                    res.set_content("{\"error\":\"stock code and market are invalid\"}", "application/json");
                    return;
                }
                stock_list.emplace_back(code, static_cast<Market>(market_value));
            }
        } catch (const nlohmann::json::exception&) {
            res.status = 400;
            res.set_content("{\"error\":\"invalid stocks parameter\"}", "application/json");
            return;
        }
    }

    auto snapshots = local ? market_store_->get_snapshots(stock_list)
                           : tdx_hq_api_->get_security_quotes(stock_list);
    if (!local && market_store_) market_store_->save_snapshots(snapshots);

    nlohmann::json ret_array = nlohmann::json::array();
    try {
        for (const auto& snap : snapshots) {
            std::string trade_date;
            std::string trade_date_source;
            if (local) {
                const std::pair<Category, const char*> candidates[] = {
                    {Category::k1Minute, "duckdb_1m"},
                    {Category::kDay, "duckdb_daily"},
                    {Category::kDayK, "duckdb_daily"},
                };
                for (const auto& [category, source] : candidates) {
                    const auto bars = market_store_->get_klines(snap.market, category, snap.code, 1, 0);
                    if (bars.empty()) continue;
                    const auto candidate_date = trade_date_from_kline(bars.front());
                    if (candidate_date > trade_date) {
                        trade_date = candidate_date;
                        trade_date_source = source;
                    }
                }
            } else {
                const auto cache_key = std::to_string(static_cast<int>(snap.market)) + ":" + snap.code;
                bool cache_hit = false;
                {
                    const auto now = std::chrono::steady_clock::now();
                    std::lock_guard<std::mutex> lock(trade_date_cache_mutex_);
                    const auto cached = trade_date_cache_.find(cache_key);
                    if (cached != trade_date_cache_.end()) {
                        const auto ttl = cached->second.date.empty()
                            ? std::chrono::seconds(10) : std::chrono::seconds(60);
                        if (now - cached->second.checked_at < ttl) {
                            trade_date = cached->second.date;
                            trade_date_source = cached->second.source;
                            cache_hit = true;
                        }
                    }
                }

                if (!cache_hit) {
                    const auto minute_bars = tdx_hq_api_->get_security_klines(
                        Category::k1Minute, snap.market, snap.code, 0, 1);
                    if (!minute_bars.empty()) {
                        trade_date = trade_date_from_kline(minute_bars.front());
                        if (!trade_date.empty()) {
                            trade_date_source = "tdx_0x052d_1m";
                            if (market_store_) {
                                market_store_->save_klines(snap.market, Category::k1Minute, snap.code, minute_bars);
                            }
                        }
                    }
                    if (trade_date.empty()) {
                        const std::pair<Category, const char*> candidates[] = {
                            {Category::kDay, "tdx_0x052d_daily"},
                            {Category::kDayK, "tdx_0x052d_daily"},
                        };
                        for (const auto& [category, source] : candidates) {
                            const auto bars = tdx_hq_api_->get_security_klines(
                                category, snap.market, snap.code, 0, 1);
                            if (bars.empty()) continue;
                            trade_date = trade_date_from_kline(bars.front());
                            if (!trade_date.empty()) {
                                trade_date_source = source;
                                if (market_store_) market_store_->save_klines(snap.market, category, snap.code, bars);
                                break;
                            }
                        }
                    }

                    // A quote's exchange date changes at most once a day; avoid
                    // one extra upstream K-line request per symbol on every poll.
                    std::lock_guard<std::mutex> lock(trade_date_cache_mutex_);
                    trade_date_cache_[cache_key] = {
                        trade_date, trade_date_source, std::chrono::steady_clock::now()};
                }
            }
            nlohmann::json j;
            to_json(j, snap);
            j["trade_date"] = trade_date.empty() ? nlohmann::json(nullptr) : nlohmann::json(trade_date);
            j["trade_date_source"] = trade_date_source.empty()
                ? nlohmann::json(nullptr) : nlohmann::json(trade_date_source);
            ret_array.emplace_back(j);
        }
    } catch (nlohmann::json::type_error& e) {
        res.status = 500;
        res.set_content("{\"error\":\"serialization error\"}", "application/json");
        return;
    }

    res.set_content(ret_array.dump(), "application/json");
}

void HttpServer::handle_get_security_list(const httplib::Request& req, httplib::Response& res, bool local) {
    if (local && (!market_store_ || !market_store_->available())) {
        res.status = 503;
        res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
        return;
    }
    auto parse_uint = [&](const char* key, int fallback, int maximum, int& value) {
        value = fallback;
        if (!req.has_param(key)) return true;
        const auto& text = req.get_param_value(key);
        if (text.empty() || text.size() > 5 || text.find_first_not_of("0123456789") != std::string::npos) return false;
        value = std::atoi(text.c_str());
        return value <= maximum;
    };
    int market_value = static_cast<int>(Market::kSH);
    int start = 0;
    if (!parse_uint("market", market_value, 1, market_value) || !parse_uint("start", 0, 65535, start)) {
        res.status = 400;
        res.set_content("{\"error\":\"market must be 0 or 1 and start must be 0..65535\"}", "application/json");
        return;
    }

    const auto market = static_cast<Market>(market_value);
    const auto infos = local ? market_store_->get_security_list(market, static_cast<std::uint32_t>(start), 1000)
                             : tdx_hq_api_->get_security_list(market, static_cast<unsigned short>(start));
    if (!local && market_store_) market_store_->save_security_list(market, static_cast<std::uint32_t>(start), infos);
    nlohmann::json result = nlohmann::json::array();
    for (const auto& info : infos) result.push_back(info);
    res.set_content(result.dump(), "application/json");
}

bool HttpServer::try_serve_cached_klines(const httplib::Request& req, httplib::Response& res,
                                         bool index_bars) {
    if (!req.has_param("cache_first") ||
        (req.get_param_value("cache_first") != "1" && req.get_param_value("cache_first") != "true") ||
        !req.has_param("code") || req.get_param_value("code").empty() ||
        !market_store_ || !market_store_->available()) {
        return false;
    }

    const int market = req.has_param("market") ? std::atoi(req.get_param_value("market").c_str()) : 0;
    const int category = req.has_param("cat") ? std::atoi(req.get_param_value("cat").c_str()) : 0;
    const int start = req.has_param("start") ? std::atoi(req.get_param_value("start").c_str()) : 0;
    const int count = req.has_param("count") ? std::atoi(req.get_param_value("count").c_str()) : 100;
    if (market < 0 || market > 1 || category < 0 || category > 11 || start < 0 || start > 65535 ||
        count <= 0 || count > 800) {
        return false;
    }

    const auto market_id = static_cast<Market>(market);
    const auto category_id = static_cast<Category>(category);
    const auto& code = req.get_param_value("code");
    auto cached = index_bars
        ? market_store_->get_index_klines(market_id, category_id, code,
                                           static_cast<std::uint32_t>(count),
                                           static_cast<std::uint32_t>(start))
        : market_store_->get_klines(market_id, category_id, code,
                                    static_cast<std::uint32_t>(count),
                                    static_cast<std::uint32_t>(start));
    if (cached.size() != static_cast<std::size_t>(count)) return false;

    nlohmann::json array = nlohmann::json::array();
    for (const auto& kline : cached) array.push_back(kline);
    res.set_header("X-Data-Source", "duckdb");
    res.set_header("X-Cache", "HIT");
    res.set_content(array.dump(), "application/json");
    return true;
}

void HttpServer::handle_get_klines(const httplib::Request& req, httplib::Response& res, bool index_bars) {
    int cat = 0;
    int market = 0;
    std::string code;
    int start = 0;
    int count = 100;

    if (req.has_param("cat")) {
        cat = std::atoi(req.get_param_value("cat").c_str());
    }
    if (req.has_param("market")) {
        market = std::atoi(req.get_param_value("market").c_str());
    }
    if (req.has_param("code")) {
        code = req.get_param_value("code");
    }
    if (req.has_param("start")) {
        start = std::atoi(req.get_param_value("start").c_str());
    }
    if (req.has_param("count")) {
        count = std::atoi(req.get_param_value("count").c_str());
    }

    if (code.empty()) {
        res.status = 400;
        res.set_content("{\"error\":\"code parameter is required\"}", "application/json");
        return;
    }

    if (market < 0 || market > 1 || cat < 0 || cat > 11 || start < 0 || start > 65535 ||
        count <= 0 || count > 800) {
        res.status = 400;
        res.set_content("{\"error\":\"market, cat, start, or count is out of range\"}",
                        "application/json");
        return;
    }

    auto res_klines = index_bars
        ? tdx_hq_api_->get_index_bars((Category)cat, (Market)market, code, start, count)
        : tdx_hq_api_->get_security_bars((Category)cat, (Market)market, code, start, count);
    if (market_store_) {
        if (index_bars) {
            market_store_->save_index_klines(static_cast<Market>(market), static_cast<Category>(cat), code, res_klines);
        } else {
            market_store_->save_klines(static_cast<Market>(market), static_cast<Category>(cat), code, res_klines);
        }
    }

    nlohmann::json array = nlohmann::json::array();
    try {
        for (const auto& k : res_klines) {
            nlohmann::json j;
            to_json(j, k);
            array.emplace_back(j);
        }
    } catch (nlohmann::json::type_error& e) {
        res.status = 500;
        res.set_content("{\"error\":\"serialization error\"}", "application/json");
        return;
    }

    res.set_header("X-Data-Source", "tdx");
    res.set_header("X-Cache", "MISS");
    res.set_content(array.dump(), "application/json");
}

void HttpServer::handle_get_k_data(const httplib::Request& req, httplib::Response& res) {
    if (!req.has_param("code") || req.get_param_value("code").empty() ||
        !req.has_param("start_date") || !req.has_param("end_date")) {
        res.status = 400;
        res.set_content("{\"error\":\"code, start_date, and end_date are required\"}", "application/json");
        return;
    }
    const auto code = req.get_param_value("code");
    const auto start_date = req.get_param_value("start_date");
    const auto end_date = req.get_param_value("end_date");
    auto valid_date = [](std::string value) {
        value.erase(std::remove(value.begin(), value.end(), '-'), value.end());
        if (value.size() != 8 || value.find_first_not_of("0123456789") != std::string::npos) return false;
        const int month = std::atoi(value.substr(4, 2).c_str());
        const int day = std::atoi(value.substr(6, 2).c_str());
        return month >= 1 && month <= 12 && day >= 1 && day <= 31;
    };
    if (!valid_date(start_date) || !valid_date(end_date)) {
        res.status = 400;
        res.set_content("{\"error\":\"dates must use YYYY-MM-DD or YYYYMMDD\"}", "application/json");
        return;
    }
    auto date_digits = [](std::string value) {
        value.erase(std::remove(value.begin(), value.end(), '-'), value.end());
        return value;
    };
    if (date_digits(start_date) > date_digits(end_date)) {
        res.status = 400;
        res.set_content("{\"error\":\"start_date must not be after end_date\"}", "application/json");
        return;
    }
    auto records = tdx_hq_api_->get_k_data(code, start_date, end_date);
    const bool sh = code.front() == '5' || code.front() == '6' || code.front() == '9' ||
        code.rfind("009", 0) == 0 || code.rfind("126", 0) == 0 || code.rfind("110", 0) == 0 ||
        code.rfind("201", 0) == 0 || code.rfind("202", 0) == 0 || code.rfind("203", 0) == 0 ||
        code.rfind("204", 0) == 0;
    if (market_store_) {
        market_store_->save_klines(sh ? Market::kSH : Market::kSZ, Category::kDayK, code, records);
    }
    nlohmann::json result = nlohmann::json::array();
    for (const auto& record : records) result.push_back(record);
    res.set_content(result.dump(), "application/json");
}

void HttpServer::handle_get_finance_info(const httplib::Request& req, httplib::Response& res, bool local) {
    int market = 0;
    std::string code;

    if (req.has_param("market")) {
        market = std::atoi(req.get_param_value("market").c_str());
    }
    if (req.has_param("code")) {
        code = req.get_param_value("code");
    }

    if (code.empty()) {
        res.status = 400;
        res.set_content("{\"error\":\"code parameter is required\"}", "application/json");
        return;
    }

    if (local) {
        if (!market_store_ || !market_store_->available()) {
            res.status = 503;
            res.set_content("{\"error\":\"DuckDB storage is unavailable\"}", "application/json");
            return;
        }
        const auto cached = market_store_->get_finance_info(static_cast<Market>(market), code);
        if (cached.empty()) {
            res.status = 404;
            res.set_content("{\"error\":\"finance record not found\"}", "application/json");
            return;
        }
        res.set_content(cached, "application/json");
        return;
    }
    auto finance_info = tdx_hq_api_->get_finance_info((Market)market, code);

    nlohmann::json j;
    j["code"] = finance_info.code;
    j["market"] = (int)finance_info.market;
    j["liutongguben"] = finance_info.liutongguben;
    j["province"] = finance_info.province;
    j["industry"] = finance_info.industry;
    j["updated_date"] = finance_info.updated_date;
    j["ipo_date"] = finance_info.ipo_date;
    j["zongguben"] = finance_info.zongguben;
    j["guojiagu"] = finance_info.guojiagu;
    j["faqirenfarengu"] = finance_info.faqirenfarengu;
    j["farengu"] = finance_info.farengu;
    j["bgu"] = finance_info.bgu;
    j["hgu"] = finance_info.hgu;
    j["zhigonggu"] = finance_info.zhigonggu;
    j["zongzichan"] = finance_info.zongzichan;
    j["liudongzichan"] = finance_info.liudongzichan;
    j["gudingzichan"] = finance_info.gudingzichan;
    j["wuxingzichan"] = finance_info.wuxingzichan;
    j["gudongrenshu"] = finance_info.gudongrenshu;
    j["liudongfuzhai"] = finance_info.liudongfuzhai;
    j["changqifuzhai"] = finance_info.changqifuzhai;
    j["zibengongjijin"] = finance_info.zibengongjijin;
    j["jingzichan"] = finance_info.jingzichan;
    j["zhuyingshouru"] = finance_info.zhuyingshouru;
    j["zhuyinglirun"] = finance_info.zhuyinglirun;
    j["yingshouzhangkuan"] = finance_info.yingshouzhangkuan;
    j["yingyelirun"] = finance_info.yingyelirun;
    j["touzishouyu"] = finance_info.touzishouyu;
    j["jingyingxianjinliu"] = finance_info.jingyingxianjinliu;
    j["zongxianjinliu"] = finance_info.zongxianjinliu;
    j["cunhuo"] = finance_info.cunhuo;
    j["lirunzonghe"] = finance_info.lirunzonghe;
    j["shuihoulirun"] = finance_info.shuihoulirun;
    j["jinglirun"] = finance_info.jinglirun;
    j["weifenpeilirun"] = finance_info.weifenlirun;
    j["meigujingzichan"] = finance_info.baoliu1;
    j["baoliu2"] = finance_info.baoliu2;

    if (market_store_) market_store_->save_finance_info(static_cast<Market>(market), code, j.dump());
    res.set_content(j.dump(), "application/json");
}

int run_server() {
    HttpServer server;
    auto config = Config::get_instance();
    int port = std::stoi(config->port);
    server.start("0.0.0.0", port);

    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    return 0;
}

}
