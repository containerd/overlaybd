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

#include <cstdint>
#include <string>
#include <vector>

// Persistent ownership tag packed into ublksrv_ctrl_dev_info.ublksrv_flags
// (copied verbatim by the kernel on ADD_DEV and preserved across daemon exits).
// Lower 16 bits are left untouched for libublksrv (UBLKSRV_F_NEED_EVENTFD etc.).
constexpr uint64_t UBLKD_FLAG_MAGIC_MASK  = 0xFFFF000000000000ULL;
constexpr uint64_t UBLKD_FLAG_MAGIC_VALUE = 0x4F42000000000000ULL; // "OB"
constexpr uint64_t UBLKD_FLAG_OWNER_MASK  = 0xFFFFFFFFFFFF0000ULL;

// Derive a 64-bit ublksrv_flags owner value from an instance seed (e.g.
// canonical cache base path or explicit --instance-tag). Bits 0..15 are 0.
uint64_t ublkd_make_owner_flags(const std::string &instance_seed);

// Returns true iff ublksrv_flags carries the "OB" magic and matches the
// expected daemon instance fingerprint in bits 16..63.
bool ublkd_flags_match_owner(uint64_t ublksrv_flags, uint64_t expected_owner_flags);

// One persisted managed device record stored at <state_dir>/<dev_id>.json.
// Pool placeholder devices are intentionally never persisted.
struct UblkdStateRecord {
    static constexpr int CURRENT_VERSION = 1;

    int version = CURRENT_VERSION;
    int dev_id = -1;
    std::string config;
    std::string config_sha256;         // optional 64-hex SHA-256 of config file contents
    std::string pending_config_sha256; // optional next config SHA-256 while live snapshot commits
    std::string mode = "exclusive";    // "exclusive" | "shared"
    int refcount = 1;
    int queue_depth = 128;
    bool writable = false;
    int64_t created_at = 0;
};

// Maximum config file size accepted for digest verification and snapshots
// (matches MAX_CONFIG_BYTES in src/image_file.cpp).
constexpr size_t UBLKD_MAX_CONFIG_FILE_BYTES = 8 * 1024 * 1024;

// Compute lowercase hex SHA-256 of an in-memory buffer or bounded local file (<= 8 MiB).
std::string ublkd_sha256_bytes(const std::string &data);
int ublkd_sha256_file(const std::string &path, std::string &hex_out, std::string &err);

enum class UblkdLocalBackingStatus {
    OK = 0,
    Missing,   // permanent local absence (ENOENT/ENOTDIR) or malformed JSON
    Transient, // non-ENOENT read/stat error (retryable)
};

// Verify that an image config and its required local backing files (upper.data,
// upper.index, upper.target, and purely local lower.file without a digest)
// still exist before UBLK_F_USER_RECOVERY, and return the config's SHA-256.
// This distinguishes permanent local-file deletion from transient errors and
// prevents upper.createIfMissing=true from creating a blank upper on recovery.
UblkdLocalBackingStatus ublkd_check_local_backing(const std::string &config_path,
                                                  std::string &sha256_out,
                                                  std::string &err);

// Pure JSON helpers (unit-tested without photon or kernel ublk).
std::string ublkd_state_serialize(const UblkdStateRecord &rec);
int ublkd_state_parse(const std::string &json, UblkdStateRecord &rec, std::string &err);

// Local per-device state directory for standalone daemon self-recovery.
// Uses atomic tmp + rename without fsync: recovery targets daemon restart/crash
// on a live host OS where the host page cache survives process exit.
class UblkdStateStore {
public:
    explicit UblkdStateStore(std::string dir) : dir_(std::move(dir)) {
    }

    const std::string &dir() const {
        return dir_;
    }

    // Create dir_ (0700) if missing and verify writability.
    int init(std::string &err);

    // Atomically write <dir_>/<dev_id>.json via tmp + rename (no fsync).
    int save(const UblkdStateRecord &rec, std::string &err);

    // Remove <dir_>/<dev_id>.json; ENOENT is treated as success.
    int remove(int dev_id, std::string &err);

    // Load a single persisted record by dev_id.
    // Returns 0 on success, 1 if the record does not exist (ENOENT), or -1 on
    // read/parse/validation error.
    int load(int dev_id, UblkdStateRecord &rec, std::string &err) const;

    // Load all valid <dev_id>.json records sorted by dev_id.
    // Corrupt, unreadable, or mismatched entries are skipped, reported via
    // warnings, and (when non-null) their filename dev_ids are recorded in
    // skipped_ids so callers do not treat them as unrecorded orphans.
    int load_all(std::vector<UblkdStateRecord> &records,
                 std::vector<std::string> &warnings,
                 std::vector<int> *skipped_ids = nullptr) const;

private:
    std::string record_path(int dev_id) const;

    std::string dir_;
    uint64_t tmp_seq_ = 0;
};
