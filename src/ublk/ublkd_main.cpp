/*
   Copyright The Overlaybd Authors

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
*/

// overlaybd-ublkd: the centralized ublk device manager daemon.
// All devices live in this process (one queue thread each) and share one
// ImageService; control plane is HTTP over a unix domain socket
// (docker.sock style). The main Photon OS thread is the sole owner of daemon
// state maps, while blocking image/device operations are offloaded to a
// Photon WorkPool so concurrent control requests never stall each other.

#include "ublk_device.h"
#include "ublkd_protocol.h"
#include "state_store.h"
#include "pool_placeholder.h"
#include "blkdev_hygiene.h"

#include "../image_service.h"
#include "../api_server.h"
#include "../image_file.h"
#include "../version.h"

#include <ublk_cmd.h>

#include <photon/common/alog.h>
#include <photon/common/utility.h>
#include <photon/io/signal.h>
#include <photon/net/http/message.h>
#include <photon/net/http/server.h>
#include <photon/net/socket.h>
#include <photon/photon.h>
#include <photon/thread/thread11.h>
#include <photon/thread/workerpool.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "../tools/CLI11.hpp"

#define UBLKD_DEFAULT_SOCK OVERLAYBD_UBLK_RUN_DIR "/ublkd.sock"

enum class RecoveryMode { off, auto_mode, manual };

static const char *recovery_mode_name(RecoveryMode mode) {
    switch (mode) {
    case RecoveryMode::auto_mode:
        return "auto";
    case RecoveryMode::manual:
        return "manual";
    default:
        return "off";
    }
}

// Orphan and shutdown sweeps must never delete UBLK_S_DEV_LIVE devices: on
// shared-kernel multi-container hosts (e.g. Kind), another PID namespace's
// live owner reports owner_pid 0 or an invisible PID, so kill(pid, 0) cannot
// distinguish a live peer from a dead process.
static bool is_sweepable_kernel_state(uint16_t state) {
    return state == UBLK_S_DEV_QUIESCED ||
           state == UBLK_S_DEV_FAIL_IO ||
           state == UBLK_S_DEV_DEAD;
}

// Worker pool of OS threads, each running its own Photon vCPU (needed by
// ImageService::create_image_file, ImageFile::~ImageFile, and UblkDevice::start).
class UblkdWorkPool : public photon::WorkPool {
public:
    UblkdWorkPool(size_t vcpu_num, int event_engine, int io_engine)
        : photon::WorkPool(vcpu_num, event_engine, io_engine, -1) {
    }

    ~UblkdWorkPool() {
        drain();
    }

    // Execute fn() on a worker vCPU, yielding the calling main-thread coroutine
    // until completion.
    template <typename Fn>
    void call_sync(Fn &&fn) {
        auto done = std::make_shared<photon::semaphore>();
        inflight_.fetch_add(1, std::memory_order_relaxed);
        async_call(new auto([this, &fn, done] {
            DEFER({
                inflight_.fetch_sub(1, std::memory_order_release);
                done->signal(1);
            });
            fn();
        }));
        done->wait(1);
    }

    // Fire-and-forget on a worker vCPU, tracked so shutdown drains it cleanly.
    template <typename Fn>
    void post(Fn &&fn) {
        inflight_.fetch_add(1, std::memory_order_relaxed);
        async_call(new auto([this, f = std::forward<Fn>(fn)]() mutable {
            DEFER(inflight_.fetch_sub(1, std::memory_order_release));
            f();
        }));
    }

    void drain() {
        while (inflight_.load(std::memory_order_acquire) > 0) {
            photon::thread_usleep(5 * 1000);
        }
    }

private:
    std::atomic<int> inflight_{0};
};

class UblkdServer : public photon::net::http::HTTPHandler {
public:
    enum class DevState { running, resizing, stopping };

    struct DevEntry {
        std::unique_ptr<UblkDevice> dev;
        std::string config;
        std::string config_sha256;
        std::string pending_config_sha256;
        DevState state = DevState::running;
        bool mode_shared = false; // acquired shared (refcounted) vs add/exclusive
        int refcount = 1;         // meaningful when mode_shared
        bool pooled = false;      // came from the warm pool, can be recycled
        int pool_slot = -1;       // which placeholder image to swap back in
        int64_t created_at = 0;
    };

    UblkdServer(ImageService *service, std::string cache_base,
                std::unique_ptr<UblkdWorkPool> work_pool)
        : service_(service), cache_base_(std::move(cache_base)),
          work_pool_(std::move(work_pool)) {
        if (service_) {
            service_->on_snapshot_prepare = [this](const std::string &cfg,
                                                   const std::string &next_bytes) {
                return handle_snapshot_prepare(cfg, next_bytes);
            };
            service_->on_snapshot_finish = [this](const std::string &cfg, bool committed) {
                handle_snapshot_finish(cfg, committed);
            };
        }
    }

    void configure_recovery(RecoveryMode mode, uint64_t owner_flags,
                            int timeout_sec,
                            std::unique_ptr<UblkdStateStore> state_store) {
        recovery_mode_ = mode;
        owner_flags_ = owner_flags;
        recovery_timeout_sec_ = timeout_sec > 0 ? timeout_sec : 60;
        state_store_ = std::move(state_store);
        destroy_on_shutdown_ = (mode == RecoveryMode::off);
    }

    bool recovery_enabled() const {
        return recovery_mode_ != RecoveryMode::off;
    }

    // Reattach all persisted devices owned by this daemon instance and sweep
    // any remaining own-tag QUIESCED/DEAD orphans (e.g. idle warm-pool slots
    // left behind by SIGKILL/OOM). Runs before prewarm_pool() and socket bind.
    void recover_on_startup() {
        if (recovery_mode_ != RecoveryMode::auto_mode || !state_store_)
            return;

        auto t0 = std::chrono::steady_clock::now();
        std::map<int, UblkKernelDevInfo> own_kernel;
        std::vector<int> kernel_ids = ublk_kernel_scan_dev_ids();
        for (int id : kernel_ids) {
            UblkKernelDevInfo kinfo;
            if (ublk_kernel_get_dev_info(id, kinfo) != 0)
                continue;
            if (ublkd_flags_match_owner(kinfo.ublksrv_flags, owner_flags_))
                own_kernel[id] = kinfo;
        }

        std::vector<UblkdStateRecord> records;
        std::vector<std::string> warnings;
        std::vector<int> skipped_ids;
        int load_ret = state_store_->load_all(records, warnings, &skipped_ids);
        if (load_ret != 0) {
            for (const auto &w : warnings)
                LOG_ERROR("ublkd startup recovery: `", w.c_str());
        } else {
            for (const auto &w : warnings)
                LOG_WARN("ublkd startup recovery: `", w.c_str());
        }

        std::set<int> recorded_ids(skipped_ids.begin(), skipped_ids.end());
        std::vector<UblkdStateRecord> candidates;
        int swept_orphans = 0;
        for (const auto &rec : records) {
            recorded_ids.insert(rec.dev_id);
            UblkKernelDevInfo kinfo;
            auto kit = own_kernel.find(rec.dev_id);
            if (kit != own_kernel.end()) {
                kinfo = kit->second;
            } else {
                // Re-query the kernel directly so a transient /dev scan or
                // GET_DEV_INFO error never deletes a valid persisted record.
                int kr = ublk_kernel_get_dev_info(rec.dev_id, kinfo);
                if (kr == -ENODEV || kr == -ENOENT) {
                    LOG_INFO("ublkd startup recovery: removing stale state for absent dev `",
                             rec.dev_id);
                    remove_persisted_entry(rec.dev_id);
                    continue;
                }
                if (kr != 0) {
                    LOG_WARN("ublkd startup recovery: GET_DEV_INFO(`) failed (`), preserving state",
                             rec.dev_id, kr);
                    continue;
                }
                if (!ublkd_flags_match_owner(kinfo.ublksrv_flags, owner_flags_)) {
                    LOG_WARN("ublkd startup recovery: dev ` has foreign owner tag, removing stale state",
                             rec.dev_id);
                    remove_persisted_entry(rec.dev_id);
                    continue;
                }
                own_kernel[rec.dev_id] = kinfo;
            }
            if (kinfo.state == UBLK_S_DEV_DEAD) {
                LOG_WARN("ublkd startup recovery: dev ` is DEAD, removing state and sweeping",
                         rec.dev_id);
                remove_persisted_entry(rec.dev_id);
                ublk_kernel_async_delete_dev(rec.dev_id);
                swept_orphans++;
                continue;
            }
            candidates.push_back(rec);
        }

        if (load_ret != 0) {
            LOG_WARN("ublkd startup recovery: skipping orphan sweep due to incomplete state enumeration");
        } else {
            auto orphan_deadline =
                std::chrono::steady_clock::now() +
                std::chrono::seconds(
                    std::max(15, std::min(recovery_timeout_sec_, 35)));
            for (const auto &kv : own_kernel) {
                int id = kv.first;
                const auto &kinfo = kv.second;
                if (recorded_ids.count(id))
                    continue;
                if (!is_sweepable_kernel_state(kinfo.state)) {
                    // Never delete UBLK_S_DEV_LIVE directly (could belong to a
                    // live peer in another PID namespace), but watch it until
                    // the kernel transitions dead-owner orphans to QUIESCED
                    // (e.g. ~5s UBLK_DAEMON_MONITOR_PERIOD on Linux 6.6 after
                    // a fast SIGKILL restart).
                    LOG_INFO("ublkd startup recovery: deferring unrecorded LIVE dev ` (state=`, pid=`) for quiesce watch",
                             id, (int)kinfo.state, kinfo.owner_pid);
                    pending_orphans_[id] = orphan_deadline;
                    continue;
                }
                LOG_INFO("ublkd startup recovery: sweeping unowned orphan dev ` (state=`)",
                         id, (int)kinfo.state);
                ublk_kernel_async_delete_dev(id);
                swept_orphans++;
            }
        }

        int recovered = 0;
        int failed = 0;
        int pending = static_cast<int>(candidates.size());
        photon::semaphore all_done;

        for (const auto &rec : candidates) {
            photon::thread_create11([this, rec, &recovered, &failed, &pending,
                                     &all_done] {
                DEFER({
                    if (--pending == 0)
                        all_done.signal(1);
                });
                // Preserve persisted shared lease semantics (mode + refcount)
                // across restarts even if --enable-shared-devices is omitted:
                // that flag gates NEW shared acquisitions, not existing leases.
                bool want_shared = (rec.mode == "shared");
                auto dev = std::make_unique<UblkDevice>(service_);
                UblkRecoverOpts ropts;
                ropts.dev_id = rec.dev_id;
                ropts.image_config_path = rec.config;
                ropts.expected_config_sha256 = rec.config_sha256;
                ropts.expected_pending_config_sha256 = rec.pending_config_sha256;
                std::string recovered_sha;
                ropts.recovered_config_sha256 = &recovered_sha;
                ropts.cache_dir = cache_base_;
                ropts.expected_owner_flags = owner_flags_;
                ropts.timeout_sec = recovery_timeout_sec_;
                ropts.require_readonly = want_shared;

                std::string rerr;
                UblkRecoverResult rres = UblkRecoverResult::Failed;
                work_pool_->call_sync([&] {
                    rres = dev->recover(ropts, rerr);
                });
                if (rres != UblkRecoverResult::OK) {
                    LOG_ERROR("ublkd startup recovery: dev ` (`) failed: `",
                              rec.dev_id, rec.config.c_str(), rerr.c_str());
                    if (rres == UblkRecoverResult::NotFound) {
                        remove_persisted_entry(rec.dev_id);
                    } else if (rres == UblkRecoverResult::Unrecoverable ||
                               rres == UblkRecoverResult::FatalPostStart ||
                               rres == UblkRecoverResult::Mismatch) {
                        remove_persisted_entry(rec.dev_id);
                        ublk_kernel_async_delete_dev(rec.dev_id);
                    } else {
                        // Transient pre-start failure (Failed) or Conflict: keep
                        // state and kernel device intact for a later retry or
                        // explicit POST /v1/recover or /v1/del.
                        LOG_WARN("ublkd startup recovery: preserving state and kernel dev ` for retry",
                                 rec.dev_id);
                    }
                    failed++;
                    return;
                }

                std::string sha =
                    !recovered_sha.empty() ? recovered_sha : rec.config_sha256;
                if (sha.empty()) {
                    std::string herr;
                    work_pool_->call_sync([&] {
                        ublkd_sha256_file(rec.config, sha, herr);
                    });
                }
                std::string resolved;
                int rp_errno = 0;
                bool has_resolved =
                    want_shared && resolve_path(rec.config, resolved, rp_errno);

                auto &entry = devices_[rec.dev_id];
                entry.dev = std::move(dev);
                entry.config = rec.config;
                entry.config_sha256 = std::move(sha);
                entry.pending_config_sha256.clear();
                entry.mode_shared = want_shared;
                entry.refcount = want_shared ? std::max(1, rec.refcount) : 1;
                entry.pooled = false;
                entry.pool_slot = -1;
                entry.created_at = rec.created_at;
                if (has_resolved)
                    shared_[resolved] = rec.dev_id;
                if (!rec.pending_config_sha256.empty() ||
                    entry.config_sha256 != rec.config_sha256) {
                    std::string serr;
                    if (persist_entry(rec.dev_id, entry, serr) != 0)
                        LOG_WARN("ublkd startup recovery: failed updating config digest for dev `: `",
                                 rec.dev_id, serr.c_str());
                }
                recovered++;
            });
        }
        if (pending > 0)
            all_done.wait(1);

        // Re-check deferred LIVE orphans once after candidate recovery so any
        // dead warm-pool slots that already quiesced are freed before prewarm.
        swept_orphans += sweep_pending_orphans(true);

        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        LOG_INFO("ublkd: startup recovery complete: recovered=` failed=` swept_orphans=` deferred_orphans=` elapsed=`ms",
                 recovered, failed, swept_orphans, (int)pending_orphans_.size(), elapsed_ms);
    }

    // Shared read-only device leases: off unless enabled. When disabled,
    // acquire(mode=shared) is not an error -- it degrades to an independent
    // device per caller (the same thing add would give), and the response
    // reports mode "exclusive" so the caller can tell sharing did not happen.
    void enable_shared_devices(bool on) {
        shared_devices_enabled_ = on;
    }

    // warm pool: off unless low > 0. Pooled devices are pre-created on
    // daemon-owned placeholder images and handed out by hot-swapping the real
    // image in, saving the ~8ms device-shell creation. Only writable images
    // are pooled for now: the attrs set at creation time (block size, RO/RW)
    // cannot change afterwards.
    void configure_pool(int low, int high, uint64_t size_gb) {
        pool_low_ = low;
        pool_high_ = high > low ? high : low;
        pool_size_gb_ = size_gb;
    }

    void prewarm_pool() {
        maybe_trigger_refill();
        while (refills_in_flight_ > 0 && !shutdown_requested)
            photon::thread_usleep(5 * 1000);
    }

    // Periodic safety-net maintenance; normal refills are also triggered
    // immediately when pool_idle_ drops below pool_low_.
    void maintain_pool() {
        if (pool_low_ > 0)
            maybe_trigger_refill();
    }

    // Periodically recheck startup-deferred LIVE orphan candidates and sweep
    // them once the kernel confirms transition to QUIESCED/FAIL_IO/DEAD.
    void maintain_orphans() {
        if (pending_orphans_.empty())
            return;
        sweep_pending_orphans(false);
    }

    ~UblkdServer() {
        shutdown_requested = true;
        // Reject new live snapshots immediately, drain any snapshot that has
        // already passed prepare so its finish hook persists the new digest,
        // and stop the snapshot TCP server before detaching/tearing down
        // devices. Keep hooks rejecting until teardown completes.
        shutting_down_ = true;
        while (snapshots_in_flight_ > 0)
            photon::thread_usleep(20 * 1000);
        if (service_ && service_->api_server != nullptr) {
            stop_api_server(service_->api_server);
            service_->api_server = nullptr;
        }
        // Wait for background refill coroutines and async worker tasks (such as
        // deferred ImageFile destruction) before building handled or tearing
        // down devices / service.
        while (refills_in_flight_ > 0)
            photon::thread_usleep(5 * 1000);
        if (work_pool_)
            work_pool_->drain();

        std::set<int> handled;
        for (const auto &kv : devices_)
            handled.insert(kv.first);
        for (const auto &p : pool_idle_) {
            if (p.dev && p.dev->dev_id() >= 0)
                handled.insert(p.dev->dev_id());
        }

        // Always stop and delete idle pool placeholder devices so they never
        // linger as QUIESCED orphans eating up ublks_max slots.
        for (auto &p : pool_idle_)
            p.dev->stop();

        bool detach_active = recovery_enabled() && !destroy_on_shutdown_;
        if (detach_active) {
            for (auto &kv : devices_)
                kv.second.dev->detach_begin();
            for (auto &kv : devices_)
                kv.second.dev->detach_finish();
        } else {
            // stop all devices in parallel: STOP first, join afterwards, so the
            // total teardown time is about the slowest device instead of the sum
            // (the bounded-DEL fallback costs 2s per device on backport kernels)
            for (auto &kv : devices_)
                kv.second.dev->stop();
            for (auto &kv : devices_) {
                kv.second.dev->wait();
                kv.second.dev->teardown();
                if (destroy_on_shutdown_)
                    remove_persisted_entry(kv.first);
            }
        }
        for (auto &p : pool_idle_) {
            p.dev->wait();
            p.dev->teardown();
            delete p.dev;
        }
        pool_idle_.clear();
        devices_.clear();
        pending_orphans_.clear();
        if (destroy_on_shutdown_)
            destroy_unmanaged_on_shutdown(handled);
        if (service_) {
            service_->on_snapshot_prepare = nullptr;
            service_->on_snapshot_finish = nullptr;
        }
        work_pool_.reset();
    }

    int handle_request(photon::net::http::Request &req, photon::net::http::Response &resp,
                       std::string_view) override {
        std::string target(req.target());
        std::string body, body_err;
        int body_code = read_body(req, body, body_err);
        int code = 404;
        std::string msg = ublkd_msg_error("unknown endpoint: " + target);

        if (body_code != 0) {
            code = body_code;
            msg = ublkd_msg_error(body_err);
        } else if (target == "/v1/add" && req.verb() == photon::net::http::Verb::POST) {
            handle_add(body, code, msg);
        } else if (target == "/v1/del" && req.verb() == photon::net::http::Verb::POST) {
            handle_del(body, code, msg);
        } else if (target == "/v1/acquire" &&
                   req.verb() == photon::net::http::Verb::POST) {
            handle_acquire(body, code, msg);
        } else if (target == "/v1/release" &&
                   req.verb() == photon::net::http::Verb::POST) {
            handle_release(body, code, msg);
        } else if (target == "/v1/resize" && req.verb() == photon::net::http::Verb::POST) {
            handle_resize(body, code, msg);
        } else if (target == "/v1/recover" &&
                   req.verb() == photon::net::http::Verb::POST) {
            handle_recover(body, code, msg);
        } else if (target == "/v1/list") {
            handle_list(code, msg);
        } else if (target == "/v1/pool") {
            code = 200;
            msg = ublkd_msg_pool(pool_low_, pool_high_, (int)pool_idle_.size(),
                                 pool_size_gb_, pool_hits_, pool_misses_);
        } else if (target == "/v1/ping") {
            code = 200;
            msg = ublkd_msg_ping(OVERLAYBD_VERSION, recovery_mode_name(recovery_mode_));
        } else if (target == "/v1/shutdown" &&
                   req.verb() == photon::net::http::Verb::POST) {
            handle_shutdown(body, code, msg);
        }

        resp.set_result(code);
        resp.headers.content_length(msg.size());
        ssize_t w = resp.write((void *)msg.c_str(), msg.size());
        if (w != (ssize_t)msg.size())
            LOG_ERRNO_RETURN(0, -1, "ublkd: send response failed, target: `", target);
        return 0;
    }

    bool shutdown_requested = false;

private:
    // Returns 0 on success (including an empty body), 413 if oversized, or
    // 400 on a short/failed read so callers never mistake errors for empty JSON.
    static int read_body(photon::net::http::Request &req, std::string &body,
                         std::string &err) {
        body.clear();
        size_t n = req.body_size();
        if (n == 0)
            return 0;
        if (n > 64 * 1024) { // requests are tiny; cap for safety
            err = "request body exceeds 64 KiB limit";
            return 413;
        }
        body.resize(n);
        ssize_t r = req.read(&body[0], n);
        if (r != (ssize_t)n) {
            body.clear();
            err = "incomplete request body";
            return 400;
        }
        return 0;
    }

    static const char *state_name(DevState state) {
        switch (state) {
        case DevState::resizing:
            return "resizing";
        case DevState::stopping:
            return "stopping";
        default:
            return "running";
        }
    }

    static bool reject_if_busy(const DevEntry &entry, int id, int &code,
                               std::string &msg) {
        if (entry.state == DevState::running)
            return false;
        code = 409;
        msg = ublkd_msg_error("device " + std::to_string(id) +
                              (entry.state == DevState::resizing
                                   ? " is being resized; retry"
                                   : " is being torn down"));
        return true;
    }

    bool resolve_path(const std::string &path, std::string &resolved, int &err_no) {
        bool ok = false;
        err_no = 0;
        work_pool_->call_sync([&] {
            char buf[PATH_MAX];
            if (realpath(path.c_str(), buf) != nullptr) {
                resolved = buf;
                ok = true;
            } else {
                err_no = errno;
            }
        });
        return ok;
    }

    // Preserve absolute caller paths verbatim so /v1/list matches callers using
    // symlinked directories, while canonicalizing relative paths so startup
    // recovery works even if the daemon restarts from a different cwd.
    static std::string persistent_config_path(const std::string &requested,
                                              const std::string &resolved) {
        if (!requested.empty() && requested[0] == '/')
            return requested;
        return resolved;
    }

    int persist_entry(int id, const DevEntry &entry, std::string &err) {
        if (!state_store_)
            return 0;
        UblkdStateRecord rec;
        rec.dev_id = id;
        rec.config = entry.config;
        rec.config_sha256 = entry.config_sha256;
        rec.pending_config_sha256 = entry.pending_config_sha256;
        rec.mode = entry.mode_shared ? "shared" : "exclusive";
        rec.refcount = entry.mode_shared ? entry.refcount : 1;
        rec.queue_depth = entry.dev->queue_depth();
        rec.writable = entry.dev->writable();
        rec.created_at = entry.created_at;
        return state_store_->save(rec, err);
    }

    int handle_snapshot_prepare(const std::string &config_path,
                                const std::string &next_config_bytes) {
        if (shutting_down_) {
            LOG_ERROR("ublkd: refusing snapshot during daemon shutdown (`)",
                      config_path.c_str());
            return -1;
        }
        if (next_config_bytes.size() > UBLKD_MAX_CONFIG_FILE_BYTES) {
            LOG_ERROR("ublkd: refusing snapshot config exceeding 8 MiB limit (`)",
                      config_path.c_str());
            return -1;
        }
        if (!state_store_) {
            snapshots_in_flight_++;
            return 0;
        }
        for (auto &kv : devices_) {
            if (kv.second.mode_shared || kv.second.config != config_path)
                continue;
            if (kv.second.state == DevState::stopping) {
                LOG_ERROR("ublkd: refusing snapshot on stopping dev ` (`)",
                          kv.first, config_path.c_str());
                return -1;
            }
            std::string prev_pending = kv.second.pending_config_sha256;
            kv.second.pending_config_sha256 = ublkd_sha256_bytes(next_config_bytes);
            std::string serr;
            if (persist_entry(kv.first, kv.second, serr) != 0) {
                kv.second.pending_config_sha256 = std::move(prev_pending);
                LOG_ERROR("ublkd: failed to persist pending snapshot digest for dev `: `",
                          kv.first, serr.c_str());
                return -1;
            }
            snapshots_in_flight_++;
            return 0;
        }
        snapshots_in_flight_++;
        return 0;
    }

    void handle_snapshot_finish(const std::string &config_path, bool committed) {
        if (snapshots_in_flight_ > 0)
            snapshots_in_flight_--;
        if (!state_store_)
            return;
        for (auto &kv : devices_) {
            if (kv.second.mode_shared || kv.second.config != config_path)
                continue;
            if (kv.second.pending_config_sha256.empty())
                return;
            if (committed)
                kv.second.config_sha256 = std::move(kv.second.pending_config_sha256);
            kv.second.pending_config_sha256.clear();
            std::string serr;
            if (persist_entry(kv.first, kv.second, serr) != 0) {
                LOG_WARN("ublkd: failed to update persisted digest after snapshot for dev `: `",
                         kv.first, serr.c_str());
            }
            return;
        }
    }

    bool is_managed_dev_id(int id) const {
        if (devices_.count(id) || recovering_dev_ids_.count(id))
            return true;
        for (const auto &p : pool_idle_) {
            if (p.dev && p.dev->dev_id() == id)
                return true;
        }
        return false;
    }

    int sweep_pending_orphans(bool force) {
        if (pending_orphans_.empty())
            return 0;
        auto now = std::chrono::steady_clock::now();
        if (!force && now < next_orphan_sweep_)
            return 0;
        next_orphan_sweep_ = now + std::chrono::milliseconds(500);

        int swept = 0;
        for (auto it = pending_orphans_.begin(); it != pending_orphans_.end();) {
            int id = it->first;
            auto deadline = it->second;
            if (is_managed_dev_id(id)) {
                it = pending_orphans_.erase(it);
                continue;
            }
            if (state_store_) {
                UblkdStateRecord rec;
                std::string lerr;
                // Only sweep if confirmed absent (1 = ENOENT); preserve if a
                // record exists or cannot be read.
                if (state_store_->load(id, rec, lerr) != 1) {
                    it = pending_orphans_.erase(it);
                    continue;
                }
            }
            UblkKernelDevInfo kinfo;
            int kr = ublk_kernel_get_dev_info(id, kinfo);
            if (kr == -ENODEV || kr == -ENOENT) {
                it = pending_orphans_.erase(it);
                continue;
            }
            if (kr != 0) {
                if (now >= deadline) {
                    LOG_WARN("ublkd: stopping deferred orphan watch for dev ` (GET_DEV_INFO=`)",
                             id, kr);
                    it = pending_orphans_.erase(it);
                } else {
                    ++it;
                }
                continue;
            }
            if (!ublkd_flags_match_owner(kinfo.ublksrv_flags, owner_flags_)) {
                it = pending_orphans_.erase(it);
                continue;
            }
            if (is_sweepable_kernel_state(kinfo.state)) {
                LOG_INFO("ublkd: sweeping deferred orphan dev ` (state=`)",
                         id, (int)kinfo.state);
                ublk_kernel_async_delete_dev(id);
                swept++;
                it = pending_orphans_.erase(it);
                continue;
            }
            if (now >= deadline) {
                LOG_WARN("ublkd: stopping deferred orphan watch for persistent LIVE dev ` (pid=`)",
                         id, kinfo.owner_pid);
                it = pending_orphans_.erase(it);
                continue;
            }
            ++it;
        }
        return swept;
    }

    bool remove_persisted_entry(int id) {
        if (!state_store_)
            return true;
        std::string err;
        if (state_store_->remove(id, err) != 0) {
            LOG_WARN("ublkd: failed to remove state for dev `: `", id, err.c_str());
            return false;
        }
        return true;
    }

    // On explicit destructive shutdown (POST /v1/shutdown {"detach":false}),
    // also remove any remaining persisted state records and delete own-tag
    // kernel devices not already torn down above (such as devices preserved
    // after a transient startup recovery failure).
    void destroy_unmanaged_on_shutdown(std::set<int> handled) {
        auto should_delete_kernel = [&](const UblkKernelDevInfo &kinfo) {
            if (!ublkd_flags_match_owner(kinfo.ublksrv_flags, owner_flags_))
                return false;
            return is_sweepable_kernel_state(kinfo.state);
        };

        if (state_store_) {
            std::vector<UblkdStateRecord> rem_records;
            std::vector<std::string> rem_warnings;
            state_store_->load_all(rem_records, rem_warnings);
            for (const auto &rec : rem_records) {
                remove_persisted_entry(rec.dev_id);
                if (handled.count(rec.dev_id))
                    continue;
                UblkKernelDevInfo kinfo;
                if (ublk_kernel_get_dev_info(rec.dev_id, kinfo) == 0 &&
                    should_delete_kernel(kinfo)) {
                    LOG_INFO("ublkd shutdown: deleting unrecovered dev ` (state=`)",
                             rec.dev_id, (int)kinfo.state);
                    ublk_kernel_delete_dev_bounded(rec.dev_id);
                }
                handled.insert(rec.dev_id);
            }
        }
        if (owner_flags_ != 0) {
            for (int id : ublk_kernel_scan_dev_ids()) {
                if (handled.count(id))
                    continue;
                UblkKernelDevInfo kinfo;
                if (ublk_kernel_get_dev_info(id, kinfo) != 0)
                    continue;
                if (!should_delete_kernel(kinfo))
                    continue;
                LOG_INFO("ublkd shutdown: deleting unmanaged own-tag dev ` (state=`)",
                         id, (int)kinfo.state);
                remove_persisted_entry(id);
                ublk_kernel_delete_dev_bounded(id);
            }
        }
    }

    void handle_shutdown(const std::string &body, int &code, std::string &msg) {
        UblkdShutdownRequest sreq;
        std::string err;
        if (ublkd_parse_shutdown(body, sreq, err) != 0) {
            code = 400;
            msg = ublkd_msg_error(err);
            return;
        }
        if (sreq.has_detach) {
            if (sreq.detach && !recovery_enabled()) {
                code = 400;
                msg = ublkd_msg_error(
                    "detach shutdown requires --recovery=auto or --recovery=manual");
                return;
            }
            destroy_on_shutdown_ = !sreq.detach;
        } else {
            destroy_on_shutdown_ = !recovery_enabled();
        }
        code = 200;
        msg = ublkd_msg_ok();
        shutdown_requested = true;
    }

    void handle_recover(const std::string &body, int &code, std::string &msg) {
        if (!recovery_enabled()) {
            code = 400;
            msg = ublkd_msg_error(
                "recovery is disabled (start daemon with --recovery=auto or --recovery=manual)");
            return;
        }
        UblkdRecoverRequest rreq;
        std::string err;
        if (ublkd_parse_recover(body, rreq, err) != 0) {
            code = 400;
            msg = ublkd_msg_error(err);
            return;
        }
        bool shared = (rreq.mode == "shared");
        if (shared && !shared_devices_enabled_) {
            code = 400;
            msg = ublkd_msg_error("shared recovery requires --enable-shared-devices");
            return;
        }
        std::string resolved;
        int rp_errno = 0;
        if (!resolve_path(rreq.config, resolved, rp_errno)) {
            code = 400;
            msg = ublkd_msg_error("image config " + rreq.config + ": " +
                                  std::string(strerror(rp_errno)));
            return;
        }
        if (devices_.count(rreq.dev_id)) {
            code = 409;
            msg = ublkd_msg_error("device " + std::to_string(rreq.dev_id) +
                                  " is already managed by this daemon");
            return;
        }
        if (recovering_dev_ids_.count(rreq.dev_id)) {
            code = 409;
            msg = ublkd_msg_error("recovery of device " + std::to_string(rreq.dev_id) +
                                  " is already in progress");
            return;
        }
        if (shared && shared_.count(resolved)) {
            code = 409;
            msg = ublkd_msg_error("a shared device for this image is already managed");
            return;
        }
        if (adds_in_flight_.count(resolved)) {
            code = 409;
            msg = ublkd_msg_error(
                "an add/acquire/recover of this image is already in progress");
            return;
        }
        recovering_dev_ids_.insert(rreq.dev_id);
        pending_orphans_.erase(rreq.dev_id);
        adds_in_flight_.insert(resolved);
        DEFER({
            recovering_dev_ids_.erase(rreq.dev_id);
            adds_in_flight_.erase(resolved);
        });

        std::string stored_config = persistent_config_path(rreq.config, resolved);
        std::string config_sha256;
        std::string expected_sha;
        std::string expected_pending_sha;
        if (state_store_) {
            UblkdStateRecord existing;
            std::string lerr;
            int lr = state_store_->load(rreq.dev_id, existing, lerr);
            if (lr < 0) {
                code = 500;
                msg = ublkd_msg_error("failed to read persisted state for dev " +
                                      std::to_string(rreq.dev_id) + ": " + lerr);
                return;
            }
            if (lr == 0) {
                expected_sha = existing.config_sha256;
                expected_pending_sha = existing.pending_config_sha256;
            }
            std::string herr;
            int hret = -1;
            work_pool_->call_sync([&] {
                hret = ublkd_sha256_file(stored_config, config_sha256, herr);
            });
            if (hret != 0) {
                code = 400;
                msg = ublkd_msg_error("cannot hash image config " + stored_config +
                                      ": " + herr);
                return;
            }
        }
        auto dev = std::make_unique<UblkDevice>(service_);
        UblkRecoverOpts ropts;
        ropts.dev_id = rreq.dev_id;
        ropts.image_config_path = stored_config;
        ropts.expected_config_sha256 = expected_sha;
        ropts.expected_pending_config_sha256 = expected_pending_sha;
        std::string recovered_sha;
        ropts.recovered_config_sha256 = &recovered_sha;
        ropts.cache_dir = cache_base_;
        ropts.expected_owner_flags = owner_flags_;
        ropts.timeout_sec =
            rreq.timeout_sec > 0 ? rreq.timeout_sec : recovery_timeout_sec_;
        ropts.require_readonly = shared;

        UblkRecoverResult rres = UblkRecoverResult::Failed;
        work_pool_->call_sync([&] {
            rres = dev->recover(ropts, err);
        });
        if (rres != UblkRecoverResult::OK) {
            if (rres == UblkRecoverResult::FatalPostStart) {
                remove_persisted_entry(rreq.dev_id);
                ublk_kernel_async_delete_dev(rreq.dev_id);
            }
            switch (rres) {
            case UblkRecoverResult::NotFound:
                code = 404;
                break;
            case UblkRecoverResult::Conflict:
            case UblkRecoverResult::Unrecoverable:
                code = 409;
                break;
            case UblkRecoverResult::Mismatch:
                code = 400;
                break;
            default:
                code = 500;
                break;
            }
            msg = ublkd_msg_error(err);
            return;
        }

        int id = dev->dev_id();
        auto &entry = devices_[id];
        entry.dev = std::move(dev);
        entry.config = stored_config;
        entry.config_sha256 =
            !recovered_sha.empty() ? std::move(recovered_sha) : std::move(config_sha256);
        entry.pending_config_sha256.clear();
        entry.mode_shared = shared;
        entry.refcount = shared ? rreq.refcount : 1;
        entry.pooled = false;
        entry.pool_slot = -1;
        entry.created_at = static_cast<int64_t>(std::time(nullptr));
        if (shared)
            shared_[resolved] = id;

        std::string serr;
        if (persist_entry(id, entry, serr) != 0) {
            // Do not leave an unpersisted device managed in --recovery=auto (it
            // would be swept as an orphan on next crash); safely detach it back
            // to QUIESCED without destroying the live block device.
            LOG_ERROR("ublkd: recovered dev ` but failed to persist state: `; detaching",
                      id, serr.c_str());
            if (shared)
                shared_.erase(resolved);
            DevEntry rollback = std::move(entry);
            devices_.erase(id);
            rollback.dev->detach_begin();
            rollback.dev->detach_finish();
            code = 500;
            msg = ublkd_msg_error("failed to persist recovered device state: " + serr);
            return;
        }
        code = 200;
        msg = ublkd_msg_acquired(id, "/dev/ublkb" + std::to_string(id),
                                 shared ? "shared" : "exclusive", entry.refcount);
        LOG_INFO("ublkd: recovered /dev/ublkb` mode ` refcount ` image `", id,
                 shared ? "shared" : "exclusive", entry.refcount,
                 stored_config.c_str());
    }

    void handle_add(const std::string &body, int &code, std::string &msg) {
        UblkdAddRequest areq;
        std::string err;
        if (ublkd_parse_add(body, areq, err) != 0) {
            code = 400;
            msg = ublkd_msg_error(err);
            return;
        }
        // Per-image in-flight guard. Note: the same-image RW race is already
        // closed by the inst0 flock (LOCK_EX excludes between fds of one
        // process too); this guard is UX -- reject the
        // duplicate immediately instead of failing it after seconds of work.
        std::string resolved;
        int rp_errno = 0;
        if (!resolve_path(areq.config, resolved, rp_errno)) {
            code = 400;
            msg = ublkd_msg_error("image config " + areq.config + ": " +
                                  strerror(rp_errno));
            return;
        }
        if (!adds_in_flight_.insert(resolved).second) {
            code = 409;
            msg = ublkd_msg_error("an add of this image is already in progress");
            return;
        }

        std::string stored_config = persistent_config_path(areq.config, resolved);
        std::string config_sha256;
        if (state_store_) {
            std::string herr;
            int hret = -1;
            work_pool_->call_sync([&] {
                hret = ublkd_sha256_file(stored_config, config_sha256, herr);
            });
            if (hret != 0) {
                adds_in_flight_.erase(resolved);
                code = 400;
                msg = ublkd_msg_error("cannot hash image config " + stored_config +
                                      ": " + herr);
                return;
            }
        }
        auto dev = std::make_unique<UblkDevice>(service_);
        UblkDeviceOpts opts;
        opts.image_config_path = stored_config;
        opts.dev_id = areq.dev_id;
        opts.queue_depth = areq.queue_depth;
        // cache tree is shared daemon-wide; cache_dir here only tells the
        // device where the cross-process RW image locks live
        opts.cache_dir = cache_base_;
        opts.enable_recovery = recovery_enabled();
        opts.ublksrv_flags = owner_flags_;
        int ret = -1;
        work_pool_->call_sync([&] {
            ret = dev->start(opts);
        });
        adds_in_flight_.erase(resolved);
        if (ret != 0) {
            code = 500;
            msg = ublkd_msg_error("device failed to start (see daemon log)");
            return;
        }
        int id = dev->dev_id();
        pending_orphans_.erase(id);
        auto &entry = devices_[id];
        entry.dev = std::move(dev);
        entry.config = stored_config;
        entry.config_sha256 = std::move(config_sha256);
        entry.created_at = static_cast<int64_t>(std::time(nullptr));
        std::string serr;
        if (persist_entry(id, entry, serr) != 0) {
            LOG_ERROR("ublkd: failed to persist state for dev `: `", id, serr.c_str());
            DevEntry rollback = std::move(entry);
            devices_.erase(id);
            rollback.dev->stop();
            rollback.dev->wait();
            rollback.dev->teardown();
            code = 500;
            msg = ublkd_msg_error("failed to persist device state: " + serr);
            return;
        }
        code = 200;
        msg = ublkd_msg_added(id, "/dev/ublkb" + std::to_string(id));
        LOG_INFO("ublkd: added /dev/ublkb` image `", id, areq.config.c_str());
    }

    void handle_del(const std::string &body, int &code, std::string &msg) {
        int id = -1;
        std::string err;
        if (ublkd_parse_del(body, id, err) != 0) {
            code = 400;
            msg = ublkd_msg_error(err);
            return;
        }
        auto it = devices_.find(id);
        if (it == devices_.end()) {
            if (recovering_dev_ids_.count(id)) {
                code = 409;
                msg = ublkd_msg_error("device " + std::to_string(id) +
                                      " is being recovered; retry");
                return;
            }
            // In recovery modes, allow /v1/del to asynchronously sweep an
            // unmanaged QUIESCED/DEAD device owned by this daemon instance.
            if (recovery_enabled()) {
                UblkKernelDevInfo kinfo;
                int kr = ublk_kernel_get_dev_info(id, kinfo);
                if (kr == 0 &&
                    ublkd_flags_match_owner(kinfo.ublksrv_flags, owner_flags_) &&
                    is_sweepable_kernel_state(kinfo.state)) {
                    remove_persisted_entry(id);
                    ublk_kernel_async_delete_dev(id);
                    code = 200;
                    msg = ublkd_msg_ok();
                    LOG_INFO("ublkd: queued async delete for unmanaged dev ` (state=`)",
                             id, (int)kinfo.state);
                    return;
                }
            }
            code = 404;
            msg = ublkd_msg_error("no such device: " + std::to_string(id));
            return;
        }
        // del is for exclusive (add-created) devices; shared devices are
        // reference-counted and must go through release, or a caller would
        // rip a device out from under other holders
        if (it->second.mode_shared) {
            code = 409;
            msg = ublkd_msg_error("device " + std::to_string(id) +
                                  " is shared (refcount " +
                                  std::to_string(it->second.refcount) +
                                  "); use /v1/release");
            return;
        }
        // stop() -> wait() yields while in-flight I/O finishes; reject overlaps,
        // then remove this entry from devices_ so a reused dev_id cannot
        // overwrite it.
        if (reject_if_busy(it->second, id, code, msg))
            return;
        it->second.state = DevState::stopping;
        DevEntry entry = std::move(it->second);
        devices_.erase(it);
        remove_persisted_entry(id);
        entry.dev->stop();
        entry.dev->wait();
        entry.dev->teardown();
        if (entry.pooled)
            free_slots_.push_back(entry.pool_slot);
        code = 200;
        msg = ublkd_msg_ok();
        LOG_INFO("ublkd: deleted /dev/ublkb`", id);
    }

    void handle_resize(const std::string &body, int &code, std::string &msg) {
        UblkdResizeRequest rreq;
        std::string err;
        if (ublkd_parse_resize(body, rreq, err) != 0) {
            code = 400;
            msg = ublkd_msg_error(err);
            return;
        }
        auto it = devices_.find(rreq.dev_id);
        if (it == devices_.end()) {
            code = 404;
            msg = ublkd_msg_error("no such device: " + std::to_string(rreq.dev_id));
            return;
        }
        if (reject_if_busy(it->second, rreq.dev_id, code, msg))
            return;
        it->second.state = DevState::resizing;
        DEFER(it->second.state = DevState::running);
        int r = it->second.dev->resize(rreq.size_gb << 30, rreq.resize_fs, err);
        if (r == 0) {
            code = 200;
            msg = ublkd_msg_ok();
            LOG_INFO("ublkd: resized dev ` to ` GB", rreq.dev_id, rreq.size_gb);
        } else {
            code = (r == -2) ? 501 : (r == -3) ? 400 : 500;
            msg = ublkd_msg_error(err);
        }
    }

    void handle_list(int &code, std::string &msg) {
        std::vector<UblkdDeviceInfo> infos;
        for (auto &kv : devices_) {
            UblkdDeviceInfo info;
            info.dev_id = kv.first;
            info.dev_path = "/dev/ublkb" + std::to_string(kv.first);
            info.config = kv.second.config;
            info.writable = kv.second.dev->writable();
            info.state = state_name(kv.second.state);
            info.mode = kv.second.mode_shared ? "shared" : "exclusive";
            info.refcount = kv.second.mode_shared ? kv.second.refcount : 0;
            infos.push_back(std::move(info));
        }
        code = 200;
        msg = ublkd_msg_list(infos);
    }

    // acquire: lease semantics. shared -> reuse one device per image
    // (refcounted); exclusive -> a fresh device (equivalent to add unless the
    // warm pool is enabled). Only read-only images may be shared.
    void handle_acquire(const std::string &body, int &code, std::string &msg) {
        UblkdAcquireRequest areq;
        std::string err;
        if (ublkd_parse_acquire(body, areq, err) != 0) {
            code = 400;
            msg = ublkd_msg_error(err);
            return;
        }
        std::string resolved;
        int rp_errno = 0;
        if (!resolve_path(areq.config, resolved, rp_errno)) {
            code = 400;
            msg = ublkd_msg_error("image config " + areq.config + ": " +
                                  strerror(rp_errno));
            return;
        }
        // shared leases only when the feature is enabled; otherwise the
        // request degrades to an independent device (see enable_shared_devices)
        bool shared = (areq.mode == "shared") && shared_devices_enabled_;
        if (areq.mode == "shared" && !shared_devices_enabled_)
            LOG_INFO("ublkd: shared device leases disabled, serving `"
                     " an independent device",
                     areq.config.c_str());

        // shared: an already-running device for this image gets one more ref
        if (shared) {
            auto sit = shared_.find(resolved);
            if (sit != shared_.end()) {
                auto dit = devices_.find(sit->second);
                if (dit != devices_.end() && dit->second.state == DevState::running) {
                    dit->second.refcount++;
                    std::string serr;
                    if (persist_entry(sit->second, dit->second, serr) != 0) {
                        dit->second.refcount--;
                        code = 500;
                        msg = ublkd_msg_error("failed to persist device state: " + serr);
                        return;
                    }
                    code = 200;
                    msg = ublkd_msg_acquired(sit->second,
                                             "/dev/ublkb" + std::to_string(sit->second),
                                             "shared", dit->second.refcount);
                    LOG_INFO("ublkd: acquire(shared) hit dev ` refcount `",
                             sit->second, dit->second.refcount);
                    return;
                }
                if (dit != devices_.end() && dit->second.state != DevState::running) {
                    code = 409;
                    msg = ublkd_msg_error("shared device for this image is being "
                                          "torn down; retry");
                    return;
                }
                shared_.erase(sit); // stale mapping, fall through to create
            }
        }

        if (adds_in_flight_.count(resolved)) {
            code = 409;
            msg = ublkd_msg_error("an acquire/add of this image is already in progress");
            return;
        }
        adds_in_flight_.insert(resolved);

        std::string stored_config = persistent_config_path(areq.config, resolved);
        std::string config_sha256;
        if (state_store_) {
            std::string herr;
            int hret = -1;
            work_pool_->call_sync([&] {
                hret = ublkd_sha256_file(stored_config, config_sha256, herr);
            });
            if (hret != 0) {
                adds_in_flight_.erase(resolved);
                code = 400;
                msg = ublkd_msg_error("cannot hash image config " + stored_config +
                                      ": " + herr);
                return;
            }
        }

        // warm pool fast path: exclusive leases may come from the pool
        std::unique_ptr<UblkDevice> dev;
        bool from_pool = false;
        int pool_slot = -1;
        if (!shared && pool_low_ > 0 && !pool_idle_.empty()) {
            // Reserve a pooled device on the main thread before yielding so
            // concurrent acquires never contend for the same device.
            PooledDev reserved = pool_idle_.back();
            pool_idle_.pop_back();
            maybe_trigger_refill();

            std::string tag = next_dev_tag();
            ImageFile *real = nullptr;
            work_pool_->call_sync([&] {
                real = service_->create_image_file(stored_config.c_str(), tag);
            });
            if (real == nullptr) {
                return_unused_pooled(reserved);
                adds_in_flight_.erase(resolved);
                code = 500;
                msg = ublkd_msg_error("cannot open image (see daemon log)");
                return;
            }

            bool matches =
                reserved.dev->writable() && !real->read_only &&
                reserved.dev->block_size() == real->block_size &&
                reserved.dev->dev_sectors() ==
                    (real->num_lbas * (uint64_t)real->block_size) >> 9;
            if (matches) {
                ImageFile *old_file = nullptr;
                ImageFileTarget *old_target = nullptr;
                auto *new_target = ublk_make_image_target(real);
                if (reserved.dev->swap_image(real, new_target, &old_file,
                                             &old_target) == 0) {
                    dev.reset(reserved.dev);
                    pool_slot = reserved.slot;
                    from_pool = true;
                    pool_hits_++;
                    // Offload placeholder ImageFile destruction off the main thread.
                    work_pool_->post([old_target, old_file] {
                        delete old_target;
                        delete old_file;
                    });
                } else {
                    delete new_target;
                    work_pool_->post([real] { delete real; });
                    // a device we cannot swap is not trustworthy: drop it
                    reserved.dev->stop();
                    reserved.dev->wait();
                    reserved.dev->teardown();
                    delete reserved.dev;
                    free_slots_.push_back(reserved.slot);
                    pool_misses_++;
                }
            } else {
                return_unused_pooled(reserved);
                work_pool_->post([real] { delete real; });
                pool_misses_++;
            }
        } else if (!shared && pool_low_ > 0) {
            pool_misses_++;
            maybe_trigger_refill();
        }

        if (!from_pool) {
            dev = std::make_unique<UblkDevice>(service_);
            UblkDeviceOpts opts;
            opts.image_config_path = stored_config;
            opts.cache_dir = cache_base_;
            opts.enable_recovery = recovery_enabled();
            opts.ublksrv_flags = owner_flags_;
            int start_ret = -1;
            work_pool_->call_sync([&] {
                start_ret = dev->start(opts);
            });
            if (start_ret != 0) {
                adds_in_flight_.erase(resolved);
                code = 500;
                msg = ublkd_msg_error("device failed to start (see daemon log)");
                return;
            }
        }
        adds_in_flight_.erase(resolved);
        // shared mode requires a read-only image (concurrent RW would corrupt
        // the upper); reject after start so writable() is known, then tear down
        if (shared && dev->writable()) {
            dev->stop();
            dev->wait();
            dev->teardown();
            code = 400;
            msg = ublkd_msg_error("cannot share a writable image (only read-only "
                                  "images may be acquired shared)");
            return;
        }
        int id = dev->dev_id();
        pending_orphans_.erase(id);
        auto &entry = devices_[id];
        entry.dev = std::move(dev);
        entry.config = stored_config;
        entry.config_sha256 = std::move(config_sha256);
        entry.mode_shared = shared;
        entry.refcount = 1;
        entry.pooled = from_pool;
        entry.pool_slot = pool_slot;
        entry.created_at = static_cast<int64_t>(std::time(nullptr));
        if (shared)
            shared_[resolved] = id;
        std::string serr;
        if (persist_entry(id, entry, serr) != 0) {
            LOG_ERROR("ublkd: failed to persist state for dev `: `", id, serr.c_str());
            if (shared)
                shared_.erase(resolved);
            DevEntry rollback = std::move(entry);
            devices_.erase(id);
            if (!rollback.pooled || !return_to_pool(id, rollback)) {
                rollback.dev->stop();
                rollback.dev->wait();
                rollback.dev->teardown();
                if (rollback.pooled)
                    free_slots_.push_back(rollback.pool_slot);
            }
            code = 500;
            msg = ublkd_msg_error("failed to persist device state: " + serr);
            return;
        }
        code = 200;
        msg = ublkd_msg_acquired(id, "/dev/ublkb" + std::to_string(id),
                                 shared ? "shared" : "exclusive", 1);
        LOG_INFO("ublkd: acquired /dev/ublkb` mode ` pooled ` image `", id,
                 shared ? "shared" : "exclusive", from_pool ? 1 : 0,
                 areq.config.c_str());
    }

    void handle_release(const std::string &body, int &code, std::string &msg) {
        int id = -1;
        std::string err;
        if (ublkd_parse_del(body, id, err) != 0) { // same body shape as del
            code = 400;
            msg = ublkd_msg_error(err);
            return;
        }
        auto it = devices_.find(id);
        if (it == devices_.end()) {
            code = 404;
            msg = ublkd_msg_error("no such device: " + std::to_string(id));
            return;
        }
        if (reject_if_busy(it->second, id, code, msg))
            return;
        if (--it->second.refcount > 0) {
            std::string serr;
            if (persist_entry(id, it->second, serr) != 0) {
                it->second.refcount++;
                LOG_ERROR("ublkd: failed to update refcount state for dev `: `",
                          id, serr.c_str());
                code = 500;
                msg = ublkd_msg_error("failed to persist device state: " + serr);
                return;
            }
            code = 200;
            msg = ublkd_msg_released(it->second.refcount);
            LOG_INFO("ublkd: release dev ` refcount `", id, it->second.refcount);
            return;
        }
        // Recycling yields in stop() -> wait() and in the pool flush/swap;
        // reject overlaps, then remove this entry from devices_ so a reused
        // dev_id cannot overwrite it. Delete persisted state BEFORE returning
        // to the pool or stopping so a crash mid-recycle never resurrects the
        // released tenant's mapping.
        it->second.state = DevState::stopping;
        if (it->second.mode_shared) {
            for (auto sit = shared_.begin(); sit != shared_.end();) {
                if (sit->second == id)
                    sit = shared_.erase(sit);
                else
                    ++sit;
            }
        }
        DevEntry entry = std::move(it->second);
        devices_.erase(it);
        bool state_removed = remove_persisted_entry(id);
        // last reference (or an exclusive lease): back to the pool only if the
        // persisted state was removed, otherwise tear the device down so a
        // crash while idle can never resurrect the released tenant's mapping.
        if (entry.pooled && state_removed && return_to_pool(id, entry)) {
            code = 200;
            msg = ublkd_msg_released(0);
            LOG_INFO("ublkd: released /dev/ublkb` back to the pool", id);
            return;
        }
        entry.dev->stop();
        entry.dev->wait();
        entry.dev->teardown();
        if (entry.pooled)
            free_slots_.push_back(entry.pool_slot);
        code = 200;
        msg = ublkd_msg_released(0);
        LOG_INFO("ublkd: released and removed /dev/ublkb`", id);
    }

    // ---- warm pool internals ------------------------------------------------

    struct PooledDev {
        UblkDevice *dev;
        int slot; // its own placeholder file set
    };

    std::string next_dev_tag() {
        return "ublk-" + std::to_string(getpid()) + "-p" + std::to_string(tag_seq_++);
    }

    void return_unused_pooled(PooledDev reserved) {
        if (!shutdown_requested && (int)pool_idle_.size() < pool_high_) {
            pool_idle_.push_back(reserved);
            return;
        }
        reserved.dev->stop();
        reserved.dev->wait();
        reserved.dev->teardown();
        delete reserved.dev;
        free_slots_.push_back(reserved.slot);
    }

    // Recycle a device: invalidate the block device's page cache, swap the
    // placeholder image back in, and park it. Any doubt -> return false and
    // let the caller tear the device down (safety over reuse).
    bool return_to_pool(int dev_id, DevEntry &entry) {
        if ((int)pool_idle_.size() >= pool_high_)
            return false;
        if (entry.dev->dev_sectors() != (pool_size_gb_ << 30) >> 9) {
            LOG_WARN("dev ` capacity drifted from the pool, not recycling", dev_id);
            return false;
        }
        std::string ph_dir = placeholder_dir();
        std::string tag = next_dev_tag();
        bool mounted = false;
        int flush_ret = 0;
        int ph_ret = -1;
        ImageFile *ph = nullptr;
        work_pool_->call_sync([&] {
            mounted = ublk_device_is_mounted(dev_id);
            if (mounted)
                return;
            flush_ret = ublk_device_flush_buffers(dev_id);
            if (flush_ret != 0)
                return;
            std::string ph_config;
            ph_ret = ublk_pool_placeholder(ph_dir, pool_size_gb_, entry.pool_slot,
                                           ph_config);
            if (ph_ret != 0)
                return;
            ph = service_->create_image_file(ph_config.c_str(), tag);
        });
        if (mounted) {
            LOG_WARN("dev ` still mounted, not recycling it", dev_id);
            return false;
        }
        if (flush_ret != 0 || ph_ret != 0 || ph == nullptr)
            return false; // stale pages could leak to the next tenant

        ImageFile *old_file = nullptr;
        ImageFileTarget *old_target = nullptr;
        auto *ph_target = ublk_make_image_target(ph);
        UblkDevice *dev = entry.dev.get();
        if (dev->swap_image(ph, ph_target, &old_file, &old_target) != 0) {
            delete ph_target;
            work_pool_->post([ph] { delete ph; });
            return false;
        }
        work_pool_->post([old_target, old_file] {
            delete old_target;
            delete old_file; // the tenant's image
        });
        // Other releases or maintenance may fill the pool while swap yields.
        if (shutdown_requested || (int)pool_idle_.size() >= pool_high_)
            return false;
        pool_idle_.push_back({entry.dev.release(), entry.pool_slot});
        return true;
    }

    std::string placeholder_dir() const {
        std::string base =
            (cache_base_.empty() ? "/opt/overlaybd/ublk_cache" : cache_base_) +
            "/daemon/placeholders";
        mkdir(base.c_str(), 0755);
        return base;
    }

    void refill_one_coro(std::string ph_dir, int slot) {
        DEFER(refills_in_flight_--);
        UblkDevice *dev = nullptr;
        work_pool_->call_sync([&] {
            std::string ph_config;
            if (ublk_pool_placeholder(ph_dir, pool_size_gb_, slot, ph_config) != 0)
                return;
            auto *cand = new UblkDevice(service_);
            UblkDeviceOpts opts;
            opts.image_config_path = ph_config;
            opts.cache_dir = cache_base_;
            opts.enable_recovery = recovery_enabled();
            opts.ublksrv_flags = owner_flags_;
            if (cand->start(opts) != 0) {
                delete cand;
                return;
            }
            dev = cand;
        });
        if (dev == nullptr) {
            free_slots_.push_back(slot);
            LOG_WARN("pool refill: device start failed, pool stays at `",
                     (int)pool_idle_.size());
            return;
        }
        pending_orphans_.erase(dev->dev_id());
        if (shutdown_requested || (int)pool_idle_.size() >= pool_high_) {
            dev->stop();
            dev->wait();
            dev->teardown();
            delete dev;
            free_slots_.push_back(slot);
            return;
        }
        LOG_INFO("pool refill: /dev/ublkb` parked (slot `, idle `)",
                 dev->dev_id(), slot, (int)pool_idle_.size() + 1);
        pool_idle_.push_back({dev, slot});
    }

    void maybe_trigger_refill() {
        if (pool_low_ <= 0 || shutdown_requested)
            return;
        int deficit = pool_low_ - ((int)pool_idle_.size() + refills_in_flight_);
        if (deficit <= 0)
            return;
        std::string ph_dir = placeholder_dir();
        for (int i = 0; i < deficit; i++) {
            int slot;
            if (!free_slots_.empty()) {
                slot = free_slots_.back();
                free_slots_.pop_back();
            } else {
                slot = next_slot_++;
            }
            refills_in_flight_++;
            photon::thread_create11(&UblkdServer::refill_one_coro, this, ph_dir, slot);
        }
    }

    ImageService *service_;
    std::string cache_base_;
    std::unique_ptr<UblkdWorkPool> work_pool_;
    std::map<int, DevEntry> devices_;
    // realpath(image config) -> dev_id of its shared device
    std::map<std::string, int> shared_;
    // realpath'd image configs with an add in progress (UX guard, see above)
    std::set<std::string> adds_in_flight_;
    std::set<int> recovering_dev_ids_;
    // Startup-deferred unrecorded LIVE own-tag dev_ids -> watch deadline.
    std::map<int, std::chrono::steady_clock::time_point> pending_orphans_;
    std::chrono::steady_clock::time_point next_orphan_sweep_{};
    // warm pool: idle devices parked on placeholder images
    std::vector<PooledDev> pool_idle_;
    std::vector<int> free_slots_; // slots of devices that went away
    int next_slot_ = 0;
    int refills_in_flight_ = 0;
    bool shared_devices_enabled_ = false; // --enable-shared-devices
    int pool_low_ = 0; // 0 = pooling disabled
    int pool_high_ = 0;
    uint64_t pool_size_gb_ = 0;
    uint64_t pool_hits_ = 0, pool_misses_ = 0;
    uint64_t tag_seq_ = 0;
    RecoveryMode recovery_mode_ = RecoveryMode::off;
    uint64_t owner_flags_ = 0;
    int recovery_timeout_sec_ = 60;
    bool destroy_on_shutdown_ = true;
    bool shutting_down_ = false;
    int snapshots_in_flight_ = 0;
    std::unique_ptr<UblkdStateStore> state_store_;
};

// entry-layer signal routing (same pattern & rationale as cli g_signal_device)
static bool *g_shutdown_flag = nullptr;

static void sigterm_handler(int signal) {
    LOG_INFO("ublkd: signal ` received, shutting down", signal);
    if (g_shutdown_flag != nullptr)
        *g_shutdown_flag = true;
}

static int default_worker_count() {
    if (const char *env = getenv("OVERLAYBD_UBLKD_WORKERS")) {
        char *end = nullptr;
        long v = strtol(env, &end, 10);
        if (end != env && *end == '\0' && v >= 1 && v <= 64)
            return static_cast<int>(v);
    }
    unsigned hw = std::thread::hardware_concurrency();
    int n = hw > 0 ? static_cast<int>(hw) : 8;
    return std::min(16, std::max(4, n));
}

int main(int argc, char **argv) {
    std::string socket_path = UBLKD_DEFAULT_SOCK;
    std::string service_config;
    std::string cache_dir;

    CLI::App app{"overlaybd-ublkd: centralized ublk device manager daemon "
                 "(all devices in one process, shared ImageService)"};
    app.add_option("--socket-path", socket_path,
                   "unix socket for the control API (default " UBLKD_DEFAULT_SOCK ")");
    app.add_option("--service-config", service_config,
                   "overlaybd service config (default /etc/overlaybd/overlaybd.json)");
    app.add_option("--cache-dir", cache_dir,
                   "cache base directory (default /opt/overlaybd/ublk_cache); "
                   "the daemon uses <base>/daemon/ for all devices and ignores "
                   "the service config's cacheDir");
    int pool_low = 0, pool_high = 0;
    uint64_t pool_size_gb = 0;
    bool enable_shared = false;
    std::string recovery_opt = "off";
    std::string state_dir;
    int recovery_timeout = 60;
    std::string instance_tag;
    int workers = default_worker_count();
    app.add_flag("--enable-shared-devices", enable_shared,
                 "let /v1/acquire with mode=shared hand the SAME device to "
                 "every consumer of a read-only image (reference counted). "
                 "Off by default: shared requests then get an independent "
                 "device each, exactly like add");
    app.add_option("--pool-low", pool_low,
                   "warm pool: keep at least N idle devices ready (0 = pooling "
                   "disabled, the default); exclusive acquires are then served "
                   "by hot-swapping the image into a pre-created device");
    app.add_option("--pool-high", pool_high,
                   "warm pool: never park more than N idle devices (default = low)");
    app.add_option("--pool-size-gb", pool_size_gb,
                   "warm pool: virtual size of pooled devices in GB; only images "
                   "of exactly this size (and matching block size, writable) can "
                   "be served from the pool");
    app.add_option("--recovery", recovery_opt,
                   "UBLK_F_USER_RECOVERY mode: off (default), auto (persist "
                   "device registry in --state-dir and auto-recover on restart), "
                   "or manual (graceful detach + external POST /v1/recover)");
    app.add_option("--state-dir", state_dir,
                   "device registry directory for --recovery=auto (default "
                   "<cache-dir>/daemon/state)");
    app.add_option("--recovery-timeout", recovery_timeout,
                   "per-device timeout in seconds waiting for QUIESCED / EBUSY "
                   "during recovery (1-600, default 60)");
    app.add_option("--instance-tag", instance_tag,
                   "instance identifier hashed into ublksrv_flags to isolate "
                   "multiple overlaybd-ublkd instances on one host (default: "
                   "canonical cache dir)");
    app.add_option("--workers", workers,
                   "worker pool thread count for blocking image/device operations "
                   "(1-64, env OVERLAYBD_UBLKD_WORKERS, default clamp(nproc, 4, 16))");
    CLI11_PARSE(app, argc, argv);

    RecoveryMode recovery_mode = RecoveryMode::off;
    if (recovery_opt == "off") {
        recovery_mode = RecoveryMode::off;
    } else if (recovery_opt == "auto") {
        recovery_mode = RecoveryMode::auto_mode;
    } else if (recovery_opt == "manual") {
        recovery_mode = RecoveryMode::manual;
    } else {
        fprintf(stderr,
                "overlaybd-ublkd: --recovery must be 'off', 'auto', or 'manual' (got '%s')\n",
                recovery_opt.c_str());
        return 1;
    }
    if (recovery_timeout < 1 || recovery_timeout > 600) {
        fprintf(stderr, "overlaybd-ublkd: --recovery-timeout must be between 1 and 600\n");
        return 1;
    }
    if (workers < 1 || workers > 64) {
        fprintf(stderr, "overlaybd-ublkd: --workers must be between 1 and 64\n");
        return 1;
    }
    if (pool_low > 0 && pool_size_gb == 0) {
        fprintf(stderr, "overlaybd-ublkd: --pool-low requires --pool-size-gb\n");
        return 1;
    }

    if (ublk_check_control_dev() != 0)
        return 1;
    if (recovery_mode != RecoveryMode::off && !ublk_kernel_supports_user_recovery()) {
        fprintf(stderr,
                "overlaybd-ublkd: --recovery=%s requested, but host kernel does not "
                "support UBLK_F_USER_RECOVERY | UBLK_F_USER_RECOVERY_REISSUE\n",
                recovery_opt.c_str());
        return 1;
    }
    mkdir(OVERLAYBD_UBLK_RUN_DIR, 0755);

    // daemon hygiene: park stdin on /dev/null so fd 0 can never be reused by
    // resource fds (a queue io_uring landing on fd 0 was observed once after
    // stdin vanished mid-session; any code treating fd 0/1/2 specially then
    // corrupts it). stdout/stderr stay attached for foreground logs.
    int devnull = open("/dev/null", O_RDWR);
    if (devnull > 0) {
        dup2(devnull, 0);
        close(devnull);
    }

    // shared cache tree + daemon flock + patched service config;
    // plain fs/flock work, safe before photon::init
    std::string patched_config;
    int cache_lock_fd = -1; // held until exit; kernel releases on any death
    if (ublk_daemon_setup_cache(cache_dir, service_config, patched_config,
                                cache_lock_fd) != 0)
        return 1;

    std::string effective_cache =
        cache_dir.empty() ? "/opt/overlaybd/ublk_cache" : cache_dir;
    uint64_t owner_flags = 0;
    std::unique_ptr<UblkdStateStore> state_store;
    if (recovery_mode != RecoveryMode::off) {
        std::string seed = instance_tag;
        if (seed.empty()) {
            char resolved_cache[PATH_MAX];
            if (realpath(effective_cache.c_str(), resolved_cache) != nullptr)
                seed = resolved_cache;
            else
                seed = effective_cache;
        }
        owner_flags = ublkd_make_owner_flags(seed);
        if (recovery_mode == RecoveryMode::auto_mode) {
            std::string effective_state =
                state_dir.empty() ? (effective_cache + "/daemon/state") : state_dir;
            state_store = std::make_unique<UblkdStateStore>(effective_state);
            std::string serr;
            if (state_store->init(serr) != 0) {
                unlink(patched_config.c_str());
                fprintf(stderr, "overlaybd-ublkd: %s\n", serr.c_str());
                return 1;
            }
        }
    }

    ImageConfigNS::GlobalConfig conf;
    conf.ParseJSON(patched_config);
    auto event_engine = ImageConfigNS::is_iouring_ioengine(conf.ioEngine())
                            ? photon::INIT_EVENT_IOURING | photon::INIT_EVENT_SIGNAL
                            : photon::INIT_EVENT_DEFAULT;
    photon::init(event_engine, photon::INIT_IO_DEFAULT);
    photon::block_all_signal();
    photon::sync_signal(SIGTERM, &sigterm_handler);
    photon::sync_signal(SIGINT, &sigterm_handler);

    ImageService *service = create_image_service(patched_config.c_str());
    if (service == nullptr) {
        unlink(patched_config.c_str());
        fprintf(stderr, "overlaybd-ublkd: failed to create image service\n");
        return 1;
    }
    // photon LOG prints adjacent string literals with quotes, keep one literal
    LOG_INFO("cache: `/daemon (service config cacheDir is overridden, see --cache-dir)",
             cache_dir.empty() ? "/opt/overlaybd/ublk_cache" : cache_dir.c_str());

    auto worker_event_engine = ImageConfigNS::is_iouring_ioengine(conf.ioEngine())
                                   ? photon::INIT_EVENT_IOURING
                                   : photon::INIT_EVENT_EPOLL;
    auto work_pool = std::make_unique<UblkdWorkPool>(
        static_cast<size_t>(workers), worker_event_engine,
        photon::INIT_IO_LIBCURL | photon::INIT_IO_LIBAIO);
    LOG_INFO("control worker pool initialized with ` threads", workers);

    auto *server = new UblkdServer(service, cache_dir, std::move(work_pool));
    g_shutdown_flag = &server->shutdown_requested;
    server->enable_shared_devices(enable_shared);
    server->configure_recovery(recovery_mode, owner_flags, recovery_timeout,
                               std::move(state_store));
    LOG_INFO("shared read-only device leases: `",
             enable_shared ? "enabled" : "disabled (each shared acquire gets "
                                         "its own device)");
    char owner_hex[32];
    snprintf(owner_hex, sizeof(owner_hex), "0x%016llx",
             (unsigned long long)owner_flags);
    LOG_INFO("user recovery mode: ` (owner_flags=`, timeout=`s)",
             recovery_mode_name(recovery_mode), owner_hex, recovery_timeout);
    if (recovery_mode == RecoveryMode::auto_mode) {
        server->recover_on_startup();
    }
    if (pool_low > 0) {
        server->configure_pool(pool_low, pool_high, pool_size_gb);
        server->prewarm_pool();
        LOG_INFO("warm pool enabled: low ` high ` size ` GB", pool_low,
                 pool_high > pool_low ? pool_high : pool_low, pool_size_gb);
    }

    auto *sock = photon::net::new_uds_server(true /* autoremove */);
    if (sock->bind(socket_path.c_str()) != 0 || sock->listen() != 0) {
        fprintf(stderr, "overlaybd-ublkd: cannot listen on %s: %s\n",
                socket_path.c_str(), strerror(errno));
        return 1;
    }
    chmod(socket_path.c_str(), 0600); // root-only control surface
    auto *http = photon::net::http::new_http_server();
    http->add_handler(server, false, "/v1");
    sock->set_handler(http->get_connection_handler());
    sock->start_loop(false);
    LOG_INFO("overlaybd-ublkd ready, control socket: `", socket_path.c_str());

    // main coroutine idles here; signal handlers and connection handlers run
    // as photon coroutines in this thread
    while (!server->shutdown_requested) {
        photon::thread_usleep(200 * 1000);
        if (!server->shutdown_requested) {
            server->maintain_orphans();
            server->maintain_pool();
        }
    }

    LOG_INFO("overlaybd-ublkd: shutting down (recovery=`) and exiting",
             recovery_mode_name(recovery_mode));
    sock->terminate();
    delete http;
    delete server; // parallel-stops and tears down every device
    delete sock;
    delete service;
    unlink(patched_config.c_str());
    photon::fini();
    return 0;
}
