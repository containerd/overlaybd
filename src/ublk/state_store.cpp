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
#include "state_store.h"

constexpr int UblkdStateRecord::CURRENT_VERSION;

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace {

constexpr size_t kMaxStateFileBytes = 64 * 1024;

// Minimal FIPS 180-4 SHA-256 so state_store stays dependency-free in unit tests.
class Sha256 {
public:
    void update(const uint8_t *data, size_t len) {
        for (size_t i = 0; i < len; i++) {
            buf_[buf_len_++] = data[i];
            if (buf_len_ == 64) {
                compress(buf_);
                bit_len_ += 512;
                buf_len_ = 0;
            }
        }
    }

    std::string final_hex() {
        bit_len_ += static_cast<uint64_t>(buf_len_) * 8;
        buf_[buf_len_++] = 0x80;
        if (buf_len_ > 56) {
            while (buf_len_ < 64)
                buf_[buf_len_++] = 0;
            compress(buf_);
            buf_len_ = 0;
        }
        while (buf_len_ < 56)
            buf_[buf_len_++] = 0;
        for (int i = 7; i >= 0; i--)
            buf_[buf_len_++] = static_cast<uint8_t>((bit_len_ >> (i * 8)) & 0xFF);
        compress(buf_);

        static const char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (uint32_t word : state_) {
            for (int shift = 28; shift >= 0; shift -= 4)
                out.push_back(kHex[(word >> shift) & 0xFU]);
        }
        return out;
    }

private:
    static inline uint32_t rotr(uint32_t x, uint32_t n) {
        return (x >> n) | (x << (32 - n));
    }

    void compress(const uint8_t block[64]) {
        static const uint32_t k[64] = {
            0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
            0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
            0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
            0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
            0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
            0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
            0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
            0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
        state_[5] += f;
        state_[6] += g;
        state_[7] += h;
    }

    uint32_t state_[8] = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                          0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
    uint8_t buf_[64] = {};
    size_t buf_len_ = 0;
    uint64_t bit_len_ = 0;
};

bool is_valid_sha256_hex(const std::string &s) {
    if (s.size() != 64)
        return false;
    for (unsigned char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return false;
    }
    return true;
}

uint32_t fnv1a_32(const std::string &s) {
    uint32_t h = 0x811c9dc5U;
    for (unsigned char c : s) {
        h ^= c;
        h *= 0x01000193U;
    }
    return h;
}

int mkdir_p_0700(const std::string &path, std::string &err) {
    if (path.empty()) {
        err = "state directory path is empty";
        return -1;
    }
    for (size_t i = 1; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/') {
            std::string cur = path.substr(0, i);
            if (cur.empty())
                continue;
            if (mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST) {
                err = "cannot create state dir " + cur + ": " + strerror(errno);
                return -1;
            }
        }
    }
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        err = "state dir " + path + " is not a directory";
        return -1;
    }
    return 0;
}

int validate_record(const UblkdStateRecord &rec, std::string &err) {
    if (rec.version != UblkdStateRecord::CURRENT_VERSION) {
        err = "unsupported state record version: " + std::to_string(rec.version);
        return -1;
    }
    if (rec.dev_id < 0) {
        err = "invalid dev_id";
        return -1;
    }
    if (rec.config.empty()) {
        err = "missing config";
        return -1;
    }
    if (!rec.config_sha256.empty() && !is_valid_sha256_hex(rec.config_sha256)) {
        err = "invalid config_sha256";
        return -1;
    }
    if (!rec.pending_config_sha256.empty() &&
        !is_valid_sha256_hex(rec.pending_config_sha256)) {
        err = "invalid pending_config_sha256";
        return -1;
    }
    if (rec.mode != "exclusive" && rec.mode != "shared") {
        err = "mode must be 'exclusive' or 'shared'";
        return -1;
    }
    if (rec.refcount < 1) {
        err = "refcount must be >= 1";
        return -1;
    }
    if (rec.mode == "exclusive" && rec.refcount != 1) {
        err = "exclusive mode requires refcount == 1";
        return -1;
    }
    if (rec.queue_depth < 1 || rec.queue_depth > 4096) {
        err = "queue_depth out of range [1, 4096]";
        return -1;
    }
    return 0;
}

bool parse_dev_id_filename(const char *name, int &dev_id_out) {
    size_t len = strlen(name);
    if (len < 6 || strcmp(name + len - 5, ".json") != 0)
        return false;
    size_t digits = len - 5;
    if (digits == 0 || digits > 9)
        return false;
    // Reject leading zeros on multi-digit names ("01.json") so each id has one filename.
    if (digits > 1 && name[0] == '0')
        return false;
    long val = 0;
    for (size_t i = 0; i < digits; i++) {
        if (!isdigit(static_cast<unsigned char>(name[i])))
            return false;
        val = val * 10 + (name[i] - '0');
    }
    if (val < 0 || val > INT_MAX)
        return false;
    dev_id_out = static_cast<int>(val);
    return true;
}

int write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        off += static_cast<size_t>(n);
    }
    return 0;
}

int read_bounded_file(const std::string &path, std::string &out, std::string &err) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        err = strerror(errno);
        return -1;
    }
    out.clear();
    char buf[4096];
    while (true) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            err = strerror(errno);
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        if (out.size() + static_cast<size_t>(n) > kMaxStateFileBytes) {
            err = "file exceeds 64 KiB limit";
            close(fd);
            return -1;
        }
        out.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    return 0;
}

} // namespace

std::string ublkd_sha256_bytes(const std::string &data) {
    Sha256 hasher;
    hasher.update(reinterpret_cast<const uint8_t *>(data.data()), data.size());
    return hasher.final_hex();
}

int ublkd_sha256_file(const std::string &path, std::string &hex_out, std::string &err) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        err = strerror(errno);
        return -1;
    }
    Sha256 hasher;
    uint8_t buf[4096];
    size_t total = 0;
    while (true) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            err = strerror(errno);
            close(fd);
            return -1;
        }
        if (n == 0)
            break;
        total += static_cast<size_t>(n);
        if (total > UBLKD_MAX_CONFIG_FILE_BYTES) {
            err = "config file exceeds 8 MiB limit";
            close(fd);
            return -1;
        }
        hasher.update(buf, static_cast<size_t>(n));
    }
    close(fd);
    hex_out = hasher.final_hex();
    return 0;
}

UblkdLocalBackingStatus ublkd_check_local_backing(const std::string &config_path,
                                                  std::string &sha256_out,
                                                  std::string &err) {
    int fd = open(config_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        int e = errno;
        err = "open image config " + config_path + ": " + strerror(e);
        return (e == ENOENT || e == ENOTDIR) ? UblkdLocalBackingStatus::Missing
                                             : UblkdLocalBackingStatus::Transient;
    }
    std::string content;
    Sha256 hasher;
    char buf[4096];
    while (true) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            close(fd);
            err = "read image config " + config_path + ": " + strerror(e);
            return (e == EISDIR) ? UblkdLocalBackingStatus::Missing
                                 : UblkdLocalBackingStatus::Transient;
        }
        if (n == 0)
            break;
        if (content.size() + static_cast<size_t>(n) > UBLKD_MAX_CONFIG_FILE_BYTES) {
            close(fd);
            err = "image config " + config_path + " exceeds 8 MiB limit";
            return UblkdLocalBackingStatus::Missing;
        }
        content.append(buf, static_cast<size_t>(n));
        hasher.update(reinterpret_cast<const uint8_t *>(buf), static_cast<size_t>(n));
    }
    close(fd);
    sha256_out = hasher.final_hex();

    rapidjson::Document doc;
    doc.Parse(content.c_str());
    if (doc.HasParseError() || !doc.IsObject()) {
        err = "image config " + config_path + " is not a valid JSON object";
        return UblkdLocalBackingStatus::Missing;
    }

    auto check_file_present = [&](const char *kind, const std::string &p) -> UblkdLocalBackingStatus {
        struct stat st;
        if (stat(p.c_str(), &st) == 0)
            return UblkdLocalBackingStatus::OK;
        int e = errno;
        err = std::string("missing local ") + kind + " " + p + ": " + strerror(e);
        return (e == ENOENT || e == ENOTDIR) ? UblkdLocalBackingStatus::Missing
                                             : UblkdLocalBackingStatus::Transient;
    };

    // If both live-snapshot journals exist, ImageFile::create_snapshot() may
    // have moved upper.data out of the way before crashing; defer upper.data
    // absence to ImageFile::recover_pending_snapshot() instead of deleting the
    // device as permanently missing.
    auto journal_exists = [&](const std::string &p, bool &exists) -> bool {
        struct stat st;
        if (lstat(p.c_str(), &st) == 0) {
            exists = true;
            return true;
        }
        int e = errno;
        if (e == ENOENT || e == ENOTDIR) {
            exists = false;
            return true;
        }
        err = "stat snapshot journal " + p + ": " + strerror(e);
        return false;
    };
    bool has_pending_snap = false;
    bool has_undo_snap = false;
    if (!journal_exists(config_path + ".snapshot", has_pending_snap) ||
        !journal_exists(config_path + ".snapshot.undo", has_undo_snap)) {
        return UblkdLocalBackingStatus::Transient;
    }
    bool pending_snapshot_undo = has_pending_snap && has_undo_snap;

    if (doc.HasMember("upper") && doc["upper"].IsObject()) {
        const auto &upper = doc["upper"];
        for (const char *key : {"data", "index", "target"}) {
            if (pending_snapshot_undo && strcmp(key, "data") == 0)
                continue;
            if (upper.HasMember(key) && upper[key].IsString() &&
                upper[key].GetStringLength() > 0) {
                auto st = check_file_present("upper file", upper[key].GetString());
                if (st != UblkdLocalBackingStatus::OK)
                    return st;
            }
        }
        bool has_target = upper.HasMember("target") && upper["target"].IsString() &&
                          upper["target"].GetStringLength() > 0;
        if (has_target && upper.HasMember("gzipIndex") && upper["gzipIndex"].IsString() &&
            upper["gzipIndex"].GetStringLength() > 0) {
            auto st = check_file_present("upper gzipIndex", upper["gzipIndex"].GetString());
            if (st != UblkdLocalBackingStatus::OK)
                return st;
        }
    }

    if (doc.HasMember("lowers") && doc["lowers"].IsArray()) {
        for (const auto &layer : doc["lowers"].GetArray()) {
            if (!layer.IsObject())
                continue;
            bool has_digest = layer.HasMember("digest") && layer["digest"].IsString() &&
                              layer["digest"].GetStringLength() > 0;
            if (!has_digest) {
                // Match ImageFile::open_localfile(): file and dir/{overlaybd.commit,
                // .commit,overlaybd.sealed} are alternative candidates; any existing
                // candidate satisfies the layer.
                std::vector<std::string> candidates;
                if (layer.HasMember("file") && layer["file"].IsString() &&
                    layer["file"].GetStringLength() > 0) {
                    candidates.push_back(layer["file"].GetString());
                }
                if (layer.HasMember("dir") && layer["dir"].IsString() &&
                    layer["dir"].GetStringLength() > 0) {
                    std::string dir = layer["dir"].GetString();
                    candidates.push_back(dir + "/overlaybd.commit");
                    candidates.push_back(dir + "/.commit");
                    candidates.push_back(dir + "/overlaybd.sealed");
                }
                if (!candidates.empty()) {
                    bool found = false;
                    bool saw_transient = false;
                    std::string last_err;
                    for (const auto &cand : candidates) {
                        std::string cerr;
                        struct stat st;
                        if (stat(cand.c_str(), &st) == 0) {
                            found = true;
                            break;
                        }
                        int e = errno;
                        cerr = "missing local lower candidate " + cand + ": " + strerror(e);
                        if (e != ENOENT && e != ENOTDIR) {
                            saw_transient = true;
                            last_err = cerr;
                        } else if (last_err.empty()) {
                            last_err = cerr;
                        }
                    }
                    if (!found) {
                        err = last_err;
                        return saw_transient ? UblkdLocalBackingStatus::Transient
                                             : UblkdLocalBackingStatus::Missing;
                    }
                }
            }
            if (layer.HasMember("targetFile") && layer["targetFile"].IsString() &&
                layer["targetFile"].GetStringLength() > 0) {
                auto st = check_file_present("lower targetFile", layer["targetFile"].GetString());
                if (st != UblkdLocalBackingStatus::OK)
                    return st;
            }
            if (layer.HasMember("gzipIndex") && layer["gzipIndex"].IsString() &&
                layer["gzipIndex"].GetStringLength() > 0) {
                auto st = check_file_present("lower gzipIndex", layer["gzipIndex"].GetString());
                if (st != UblkdLocalBackingStatus::OK)
                    return st;
            }
        }
    }
    return UblkdLocalBackingStatus::OK;
}

uint64_t ublkd_make_owner_flags(const std::string &instance_seed) {
    uint32_t fp = fnv1a_32(instance_seed);
    return UBLKD_FLAG_MAGIC_VALUE | (static_cast<uint64_t>(fp) << 16);
}

bool ublkd_flags_match_owner(uint64_t ublksrv_flags, uint64_t expected_owner_flags) {
    if ((expected_owner_flags & UBLKD_FLAG_MAGIC_MASK) != UBLKD_FLAG_MAGIC_VALUE)
        return false;
    return (ublksrv_flags & UBLKD_FLAG_OWNER_MASK) ==
           (expected_owner_flags & UBLKD_FLAG_OWNER_MASK);
}

std::string ublkd_state_serialize(const UblkdStateRecord &rec) {
    rapidjson::Document doc;
    doc.SetObject();
    auto &a = doc.GetAllocator();
    doc.AddMember("version", rec.version, a);
    doc.AddMember("dev_id", rec.dev_id, a);
    doc.AddMember("config", rapidjson::Value(rec.config.c_str(), a), a);
    if (!rec.config_sha256.empty())
        doc.AddMember("config_sha256", rapidjson::Value(rec.config_sha256.c_str(), a), a);
    if (!rec.pending_config_sha256.empty())
        doc.AddMember("pending_config_sha256",
                      rapidjson::Value(rec.pending_config_sha256.c_str(), a), a);
    doc.AddMember("mode", rapidjson::Value(rec.mode.c_str(), a), a);
    doc.AddMember("refcount", rec.refcount, a);
    doc.AddMember("queue_depth", rec.queue_depth, a);
    doc.AddMember("writable", rec.writable, a);
    doc.AddMember("created_at", rec.created_at, a);

    rapidjson::StringBuffer sb;
    rapidjson::Writer<rapidjson::StringBuffer> writer(sb);
    doc.Accept(writer);
    return sb.GetString();
}

int ublkd_state_parse(const std::string &json, UblkdStateRecord &rec, std::string &err) {
    rapidjson::Document doc;
    doc.Parse(json.c_str());
    if (doc.HasParseError() || !doc.IsObject()) {
        err = "state record is not a JSON object";
        return -1;
    }
    if (!doc.HasMember("version") || !doc["version"].IsInt()) {
        err = "missing or invalid field: version";
        return -1;
    }
    if (!doc.HasMember("dev_id") || !doc["dev_id"].IsInt()) {
        err = "missing or invalid field: dev_id";
        return -1;
    }
    if (!doc.HasMember("config") || !doc["config"].IsString() ||
        doc["config"].GetStringLength() == 0) {
        err = "missing or invalid field: config";
        return -1;
    }
    if (!doc.HasMember("mode") || !doc["mode"].IsString()) {
        err = "missing or invalid field: mode";
        return -1;
    }
    if (!doc.HasMember("refcount") || !doc["refcount"].IsInt()) {
        err = "missing or invalid field: refcount";
        return -1;
    }

    UblkdStateRecord parsed;
    parsed.version = doc["version"].GetInt();
    parsed.dev_id = doc["dev_id"].GetInt();
    parsed.config = doc["config"].GetString();
    if (doc.HasMember("config_sha256")) {
        if (!doc["config_sha256"].IsString()) {
            err = "invalid field: config_sha256";
            return -1;
        }
        parsed.config_sha256 = doc["config_sha256"].GetString();
    }
    if (doc.HasMember("pending_config_sha256")) {
        if (!doc["pending_config_sha256"].IsString()) {
            err = "invalid field: pending_config_sha256";
            return -1;
        }
        parsed.pending_config_sha256 = doc["pending_config_sha256"].GetString();
    }
    parsed.mode = doc["mode"].GetString();
    parsed.refcount = doc["refcount"].GetInt();
    if (doc.HasMember("queue_depth")) {
        if (!doc["queue_depth"].IsInt()) {
            err = "invalid field: queue_depth";
            return -1;
        }
        parsed.queue_depth = doc["queue_depth"].GetInt();
    }
    if (doc.HasMember("writable")) {
        if (!doc["writable"].IsBool()) {
            err = "invalid field: writable";
            return -1;
        }
        parsed.writable = doc["writable"].GetBool();
    }
    if (doc.HasMember("created_at")) {
        if (!doc["created_at"].IsInt64()) {
            err = "invalid field: created_at";
            return -1;
        }
        parsed.created_at = doc["created_at"].GetInt64();
    }

    if (validate_record(parsed, err) != 0)
        return -1;
    rec = std::move(parsed);
    return 0;
}

std::string UblkdStateStore::record_path(int dev_id) const {
    return dir_ + "/" + std::to_string(dev_id) + ".json";
}

int UblkdStateStore::init(std::string &err) {
    if (mkdir_p_0700(dir_, err) != 0)
        return -1;
    std::string probe = dir_ + "/.probe." + std::to_string(getpid());
    int fd = open(probe.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        err = "state dir " + dir_ + " is not writable: " + strerror(errno);
        return -1;
    }
    close(fd);
    unlink(probe.c_str());
    return 0;
}

int UblkdStateStore::save(const UblkdStateRecord &rec, std::string &err) {
    if (validate_record(rec, err) != 0)
        return -1;
    std::string payload = ublkd_state_serialize(rec);
    std::string tmp = dir_ + "/." + std::to_string(rec.dev_id) + ".json.tmp." +
                      std::to_string(getpid()) + "." + std::to_string(tmp_seq_++);
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        err = "open " + tmp + ": " + strerror(errno);
        return -1;
    }
    if (write_all(fd, payload.data(), payload.size()) != 0) {
        int saved = errno;
        close(fd);
        unlink(tmp.c_str());
        err = "write " + tmp + ": " + strerror(saved);
        return -1;
    }
    if (close(fd) != 0) {
        int saved = errno;
        unlink(tmp.c_str());
        err = "close " + tmp + ": " + strerror(saved);
        return -1;
    }
    std::string final_path = record_path(rec.dev_id);
    if (rename(tmp.c_str(), final_path.c_str()) != 0) {
        int saved = errno;
        unlink(tmp.c_str());
        err = "rename " + tmp + " -> " + final_path + ": " + strerror(saved);
        return -1;
    }
    return 0;
}

int UblkdStateStore::remove(int dev_id, std::string &err) {
    if (dev_id < 0) {
        err = "invalid dev_id";
        return -1;
    }
    std::string path = record_path(dev_id);
    if (unlink(path.c_str()) != 0 && errno != ENOENT) {
        err = "unlink " + path + ": " + strerror(errno);
        return -1;
    }
    return 0;
}

int UblkdStateStore::load(int dev_id, UblkdStateRecord &rec, std::string &err) const {
    if (dev_id < 0) {
        err = "invalid dev_id";
        return -1;
    }
    std::string path = record_path(dev_id);
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT)
            return 1;
        err = "open " + path + ": " + strerror(errno);
        return -1;
    }
    close(fd);
    std::string content;
    if (read_bounded_file(path, content, err) != 0)
        return -1;
    UblkdStateRecord parsed;
    if (ublkd_state_parse(content, parsed, err) != 0)
        return -1;
    if (parsed.dev_id != dev_id) {
        err = "state record dev_id " + std::to_string(parsed.dev_id) +
              " != expected " + std::to_string(dev_id);
        return -1;
    }
    rec = std::move(parsed);
    return 0;
}

int UblkdStateStore::load_all(std::vector<UblkdStateRecord> &records,
                              std::vector<std::string> &warnings,
                              std::vector<int> *skipped_ids) const {
    records.clear();
    warnings.clear();
    if (skipped_ids != nullptr)
        skipped_ids->clear();
    DIR *dp = opendir(dir_.c_str());
    if (dp == nullptr) {
        if (errno == ENOENT)
            return 0;
        warnings.push_back("cannot open state dir " + dir_ + ": " + strerror(errno));
        return -1;
    }
    struct dirent *ent;
    while (true) {
        errno = 0;
        ent = readdir(dp);
        if (ent == nullptr)
            break;
        if (ent->d_name[0] == '.')
            continue;
        int filename_id = -1;
        if (!parse_dev_id_filename(ent->d_name, filename_id)) {
            warnings.push_back(std::string("ignoring unexpected state entry: ") +
                               ent->d_name);
            continue;
        }
        std::string path = dir_ + "/" + ent->d_name;
        std::string content, err;
        if (read_bounded_file(path, content, err) != 0) {
            warnings.push_back("skipping unreadable state file " + path + ": " + err);
            if (skipped_ids != nullptr)
                skipped_ids->push_back(filename_id);
            continue;
        }
        UblkdStateRecord rec;
        if (ublkd_state_parse(content, rec, err) != 0) {
            warnings.push_back("skipping corrupt state file " + path + ": " + err);
            if (skipped_ids != nullptr)
                skipped_ids->push_back(filename_id);
            continue;
        }
        if (rec.dev_id != filename_id) {
            warnings.push_back("skipping mismatched state file " + path +
                               ": dev_id " + std::to_string(rec.dev_id) +
                               " != filename " + std::to_string(filename_id));
            if (skipped_ids != nullptr)
                skipped_ids->push_back(filename_id);
            continue;
        }
        records.push_back(std::move(rec));
    }
    int readdir_err = errno;
    closedir(dp);
    if (readdir_err != 0) {
        warnings.push_back("readdir failed for state dir " + dir_ + ": " +
                           strerror(readdir_err));
        return -1;
    }
    std::sort(records.begin(), records.end(),
              [](const UblkdStateRecord &a, const UblkdStateRecord &b) {
                  return a.dev_id < b.dev_id;
              });
    return 0;
}
