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

int UblkdStateStore::load_all(std::vector<UblkdStateRecord> &records,
                              std::vector<std::string> &warnings) const {
    records.clear();
    warnings.clear();
    DIR *dp = opendir(dir_.c_str());
    if (dp == nullptr) {
        if (errno == ENOENT)
            return 0;
        warnings.push_back("cannot open state dir " + dir_ + ": " + strerror(errno));
        return -1;
    }
    struct dirent *ent;
    while ((ent = readdir(dp)) != nullptr) {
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
            continue;
        }
        UblkdStateRecord rec;
        if (ublkd_state_parse(content, rec, err) != 0) {
            warnings.push_back("skipping corrupt state file " + path + ": " + err);
            continue;
        }
        if (rec.dev_id != filename_id) {
            warnings.push_back("skipping mismatched state file " + path +
                               ": dev_id " + std::to_string(rec.dev_id) +
                               " != filename " + std::to_string(filename_id));
            continue;
        }
        records.push_back(std::move(rec));
    }
    closedir(dp);
    std::sort(records.begin(), records.end(),
              [](const UblkdStateRecord &a, const UblkdStateRecord &b) {
                  return a.dev_id < b.dev_id;
              });
    return 0;
}
