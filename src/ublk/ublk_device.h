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
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

// pidfiles (<dev_id>.pid, created by libublksrv) live here; `del` and `list`
// discover overlaybd-ublk daemons through this directory only.
#define OVERLAYBD_UBLK_RUN_DIR "/var/run/overlaybd-ublk"
#define UBLK_CONTROL_DEV "/dev/ublk-control"

struct UblkDeviceOpts {
    std::string image_config_path;   // overlaybd image config (config.v1.json)
    std::string service_config_path; // global service config, empty = default
    // per-device log file; empty = shared log from the global service config.
    // With one process per device, daemons sharing one log file interleave
    // indistinguishable lines and race on rotation, so a dedicated path per
    // device is recommended when running multiple devices.
    std::string log_path;
    // base directory for this device's cache; empty = /opt/overlaybd/ublk_cache.
    // Cache isolation is always on: caches live in <base>/<image-key>/<instance>/
    // (key = hash of the image config's realpath) guarded by an exclusive
    // flock, because the file cache's locking is in-process only.
    std::string cache_dir;
    // explicit cache instance name; empty = auto slot (inst0, inst1, ...).
    // Lets callers with a stable identity (e.g. a future snapshotter) pin
    // an instance; only meaningful for read-only images.
    std::string instance_id;
    int dev_id = -1;                 // -1: let the kernel allocate
    int queue_depth = 128;
    bool enable_recovery = false;    // set UBLK_F_USER_RECOVERY | REISSUE
    uint64_t ublksrv_flags = 0;      // persisted owner tag (upper 48 bits only)
};

enum class UblkRecoverResult {
    OK = 0,
    NotFound,       // kernel has no such dev_id (-ENODEV)
    Conflict,       // foreign owner tag, live owner, or unsupported queue count
    Mismatch,       // reopened image geometry or RO/RW attrs differ from kernel
    Unrecoverable,  // device is already DEAD
    Failed,         // failed before START_USER_RECOVERY (device left untouched)
    FatalPostStart, // failed after START_USER_RECOVERY (caller must async-delete)
};

struct UblkRecoverOpts {
    int dev_id = -1;
    std::string image_config_path;
    std::string expected_config_sha256; // optional; verified before START_USER_RECOVERY
    // Optional alternate digest accepted when recovering right after a live
    // snapshot renamed the config before post-commit state refresh completed.
    std::string expected_pending_config_sha256;
    std::string *recovered_config_sha256 = nullptr; // optional out: actual config SHA-256
    std::string cache_dir;              // RW lock base directory
    uint64_t expected_owner_flags = 0;
    int timeout_sec = 60;
    bool require_readonly = false;      // reject writable images before START_RECOVERY
};

// Check /dev/ublk-control and report a clear error if unusable.
// Returns 0 on success, -1 (with message on stderr) otherwise.
int ublk_check_control_dev();

// Run one overlaybd-ublk device until SIGTERM/SIGINT (process == device).
// On readiness the block device path ("/dev/ublkbN\n") is
// written to ready_fd (the add command's sync-ready contract); ready_fd
// is closed afterwards unless it is stdout/stderr. Returns the process
// exit code.
int run_ublk_device(const UblkDeviceOpts &opts, int ready_fd);

// Daemon-side cache setup. All devices of a daemon share
// one cache tree <base>/daemon/{registry_cache,gzip_cache}: creates it,
// takes an exclusive flock on <base>/daemon/.lock (a second daemon on the
// same base is refused), and writes a service config copy patched to that
// tree (the cacheDir of the original service config is deliberately
// ignored -- single-valued rule, and the default keeps clear of tcmu's
// /opt/overlaybd/registry_cache). Returns 0 and the lock fd (held for the
// daemon's lifetime) or -1 with a message on stderr.
int ublk_daemon_setup_cache(const std::string &cache_base,
                            const std::string &service_config_path,
                            std::string &patched_config, int &lock_fd);

// Kernel-view device access for del/list:
// STOP/DEL are per-dev_id control commands that any root process may send
// through /dev/ublk-control -- no owner process needed. Ops therefore work
// on orphans (owner killed -9) and never rely on pidfiles. Commands are
// sent ioctl-encoded first with a legacy-opcode retry (old backport
// kernels may predate UBLK_F_CMD_IOCTL_ENCODE).
struct UblkKernelDevInfo {
    int dev_id = -1;
    int owner_pid = -1;    // the serving process as the KERNEL sees it
    uint16_t state = 0;    // UBLK_S_DEV_DEAD/LIVE/QUIESCED/FAIL_IO
    uint64_t flags = 0;
    uint64_t ublksrv_flags = 0;
};
int ublk_kernel_get_dev_info(int dev_id, UblkKernelDevInfo &info); // -ENODEV: gone
int ublk_kernel_stop_dev(int dev_id);
int ublk_kernel_del_dev(int dev_id);
// Kernel feature probes (cached per process via UBLK_U_CMD_GET_FEATURES).
bool ublk_kernel_supports_user_recovery();
bool ublk_kernel_supports_quiesce();
// Scan /dev/ublkc* and return sorted kernel ublk device IDs.
std::vector<int> ublk_kernel_scan_dev_ids();
// Non-blocking teardown for unrecoverable or orphaned devices. Tries
// UBLK_U_CMD_DEL_DEV_ASYNC first; on kernels lacking it (e.g. Linux 6.6),
// sends STOP_DEV immediately so openers receive EIO, then runs blocking
// DEL_DEV on a detached background thread.
void ublk_kernel_async_delete_dev(int dev_id);
// Bounded-wait teardown for explicit destructive shutdown: tries
// UBLK_U_CMD_DEL_DEV_ASYNC first, otherwise sends STOP_DEV and waits briefly
// for DEL_DEV to finish before process exit (detaching only if still held).
void ublk_kernel_delete_dev_bounded(int dev_id);

class ImageService;
class ImageFile;
class ImageFileTarget;

// Build the dispatch target wrapping an ImageFile: the adapter type
// lives in ublk_device.cpp, so hot-swap callers need this factory. Caller
// owns the result and hands it to UblkDevice::swap_image().
ImageFileTarget *ublk_make_image_target(ImageFile *file);
struct ublksrv_ctrl_dev;
struct ublksrv_dev;
namespace photon {
class semaphore;
}

// One ublk device: image open, ctrl dev lifecycle, queue event-loop thread.
// Two construction paths:
//  - CLI (default ctor + run()): owns its ImageService, with the mandatory
//    per-image cache isolation (image key + instance slots);
//  - daemon (inject a shared ImageService + start/wait/stop): cache patching
//    and instance slots are skipped -- all devices of the daemon share one
//    cache directory, whose concurrency is covered by in-process locks.
class UblkDevice {
public:
    UblkDevice() = default;
    explicit UblkDevice(ImageService *shared_service)
        : imgservice_(shared_service), owns_service_(false) {
    }
    ~UblkDevice();

    UblkDevice(const UblkDevice &) = delete;
    UblkDevice &operator=(const UblkDevice &) = delete;

    // CLI blocking path: init_service + start + readiness + wait + teardown.
    int run(const UblkDeviceOpts &opts, int ready_fd);

    // Daemon path. start() brings the device up (0 = ready, dev_id() valid);
    // a partial device is cleaned up internally on failure (no leftovers in
    // the kernel). wait() blocks until the queue exits and releases the
    // queue/dev resources; teardown() deletes the ublk device and the image.
    int start(const UblkDeviceOpts &opts);
    // Reattach to an existing QUIESCED ublk device created with
    // UBLK_F_USER_RECOVERY. Performs all fallible checks (info, params, image
    // open, geometry/RO match) before START_USER_RECOVERY so Linux 6.6 never
    // sees a second START_USER_RECOVERY on the same device.
    UblkRecoverResult recover(const UblkRecoverOpts &opts, std::string &err);
    void wait();
    void stop(); // request stop; safe from a photon signal coroutine
    void teardown();

    // Graceful detach without STOP_DEV or DEL_DEV (for UBLK_F_USER_RECOVERY
    // restarts). Split into begin/finish so the daemon can quiesce all active
    // devices concurrently before joining their queue threads.
    void detach_begin();
    void detach_finish();

    // Online grow: image layer (ImageFile::resize, optionally ext4)
    // + kernel layer (UBLK_U_CMD_UPDATE_SIZE). Writable images only; the
    // kernel must support UBLK_F_UPDATE_SIZE (mainline >= 6.11).
    // Returns 0 = ok; -1 = internal error; -2 = kernel lacks the feature;
    // -3 = invalid request (read-only device / shrink). err says why.
    int resize(uint64_t new_size_bytes, bool resize_fs, std::string &err);

    // Hot-swap the backing image (warm pool). The queue thread is the
    // only reader of the dispatch target and runs on a single photon vcpu,
    // so the swap is performed by the queue thread itself at a moment when
    // inflight == 0 -- no atomics, no reader/writer race. Callers (the
    // daemon's control coroutine) block until the queue thread acknowledges,
    // with a bounded wait. The device keeps its ublk identity (dev_id,
    // block size, RO/RW attrs, capacity), so only images matching the
    // pool key may be swapped in. Takes ownership of both objects and
    // returns the previous ImageFile/target through the out params for the
    // caller to release. Returns 0, or -1 on timeout/teardown.
    int swap_image(ImageFile *new_file, ImageFileTarget *new_target,
                   ImageFile **old_file, ImageFileTarget **old_target);

    // Pool key components: what the kernel fixed at creation time and thus
    // constrains which images may be swapped in.
    uint64_t dev_sectors() const;
    uint32_t block_size() const;

    int dev_id() const {
        return dev_id_;
    }
    int queue_depth() const {
        return queue_depth_;
    }
    bool writable() const;
    uint64_t image_size() const; // needed by the init_tgt callback

private:
    int init_service(const UblkDeviceOpts &opts); // CLI path only
    void cleanup_failed_start(bool dev_added);    // no half-created device stays
    int setup_cache_root(const UblkDeviceOpts &opts, std::string &cache_root);
    int acquire_rw_image_lock(const UblkDeviceOpts &opts); // daemon path only
    int claim_instance(const std::string &image_root, const std::string &inst,
                       std::string &cache_root);
    int set_dev_parameters();
    void ctrl_del_and_deinit();
    void queue_loop(const struct ublksrv_dev *dev, photon::semaphore *started,
                    int *init_ret);

    ImageService *imgservice_ = nullptr;
    ImageFile *file_ = nullptr;
    ImageFileTarget *target_ = nullptr;
    // hot-swap handshake with the queue thread; owned by the caller
    // of swap_image, published to the queue thread through swap_pending_
    struct SwapRequest;
    std::atomic<SwapRequest *> swap_pending_{nullptr};
    // Wakes the queue loop when a swap is posted: the loop otherwise sleeps up
    // to a second on the ring fd, which would make a hot swap slower than
    // creating a device from scratch. Cross-thread signalling goes through the
    // eventfd only; the interrupt itself happens inside the queue thread's own
    // vcpu (this photon build has no cross-vcpu safe_thread_interrupt).
    int swap_efd_ = -1;
    struct ublksrv_ctrl_dev *ctrl_dev_ = nullptr;
    const struct ublksrv_dev *dev_ = nullptr;
    const struct ublksrv_queue *detached_q_ = nullptr;
    std::thread queue_thread_;
    std::atomic<bool> queue_exited_{false};
    std::atomic<bool> detach_requested_{false};
    std::atomic<bool> quiesce_detaching_{false};
    bool stop_requested_ = false;     // stop() was called (signal/daemon del)
    bool recovery_enabled_ = false;   // created/recovered with USER_RECOVERY
    bool quiesce_enabled_ = false;    // device supports UBLK_F_QUIESCE (6.15+)
    bool suppress_part_scan_ = false; // drop CAP_SYS_ADMIN on queue thread
    unsigned ring_flags_ = 0;         // queue io_uring flags, probed in start()
    int cache_lock_fd_ = -1;          // held for the device's lifetime
    // human-readable reason of a failed bring-up; relayed to the add
    // command's console through the ready pipe (daemonized childs lose
    // stderr, and alog is not yet redirected during early setup)
    std::string last_error_;
    // CLI path: patched service config path, kept alive until teardown
    // (create_image_file re-parses it for the global download defaults)
    std::string patched_config_path_;
    int dev_id_ = -1;
    int queue_depth_ = 128;
    bool owns_service_ = true;
    bool torn_down_ = false;
};
