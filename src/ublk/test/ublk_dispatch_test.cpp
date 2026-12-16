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
#include "../cli.h"
#include "../config_patch.h"
#include "../io_dispatch.h"

#include <gtest/gtest.h>
#include <linux/falloc.h>
#include <ublk_cmd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

// ---------------------------------------------------------------------------
// io_dispatch: in-memory UblkIOTarget covering the ImageFile seam
// ---------------------------------------------------------------------------

class MemTarget : public UblkIOTarget {
public:
    explicit MemTarget(size_t size) : data(size, 0) {
    }

    ssize_t preadv(const struct iovec *iov, int iovcnt, off_t offset) override {
        if (fail_read) {
            errno = EIO;
            return -1;
        }
        ssize_t done = 0;
        for (int i = 0; i < iovcnt; i++) {
            size_t n = iov[i].iov_len;
            if (short_read && n > 0)
                n -= 1; // simulate partial read
            memcpy(iov[i].iov_base, data.data() + offset + done, n);
            done += n;
            if (short_read)
                break;
        }
        return done;
    }

    ssize_t pwritev(const struct iovec *iov, int iovcnt, off_t offset) override {
        if (write_errno != 0) {
            errno = write_errno;
            return -1;
        }
        ssize_t done = 0;
        for (int i = 0; i < iovcnt; i++) {
            memcpy(data.data() + offset + done, iov[i].iov_base, iov[i].iov_len);
            done += iov[i].iov_len;
        }
        return done;
    }

    int fdatasync() override {
        sync_cnt++;
        return sync_ret;
    }

    int fallocate(int mode, off_t offset, off_t len) override {
        last_fallocate_mode = mode;
        if (fallocate_ret == 0)
            memset(data.data() + offset, 0, len); // punch hole => read zeros
        return fallocate_ret;
    }

    std::vector<char> data;
    bool fail_read = false;
    bool short_read = false;
    int write_errno = 0;
    int sync_ret = 0;
    int sync_cnt = 0;
    int fallocate_ret = 0;
    int last_fallocate_mode = -1;
};

TEST(io_dispatch, write_then_read_roundtrip) {
    MemTarget tgt(1 << 20);
    char wbuf[4096], rbuf[4096];
    memset(wbuf, 0xab, sizeof(wbuf));

    int ret = ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE, 8192, sizeof(wbuf), wbuf);
    EXPECT_EQ(ret, (int)sizeof(wbuf));

    ret = ublk_dispatch_io(&tgt, UBLK_IO_OP_READ, 8192, sizeof(rbuf), rbuf);
    EXPECT_EQ(ret, (int)sizeof(rbuf));
    EXPECT_EQ(memcmp(wbuf, rbuf, sizeof(rbuf)), 0);
}

TEST(io_dispatch, read_failure_maps_to_eio) {
    MemTarget tgt(1 << 20);
    char buf[512];
    tgt.fail_read = true;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_READ, 0, sizeof(buf), buf), -EIO);
}

TEST(io_dispatch, partial_read_is_an_error) {
    MemTarget tgt(1 << 20);
    char buf[512];
    tgt.short_read = true;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_READ, 0, sizeof(buf), buf), -EIO);
}

TEST(io_dispatch, write_erofs_is_propagated) {
    MemTarget tgt(1 << 20);
    char buf[512] = {};
    tgt.write_errno = EROFS;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE, 0, sizeof(buf), buf), -EROFS);
    tgt.write_errno = ENOSPC; // any other write error becomes EIO
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE, 0, sizeof(buf), buf), -EIO);
}

TEST(io_dispatch, flush_maps_to_fdatasync) {
    MemTarget tgt(1 << 20);
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_FLUSH, 0, 0, nullptr), 0);
    EXPECT_EQ(tgt.sync_cnt, 1);
    tgt.sync_ret = -1;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_FLUSH, 0, 0, nullptr), -EIO);
}

TEST(io_dispatch, discard_and_write_zeroes) {
    MemTarget tgt(1 << 20);
    char wbuf[4096], rbuf[4096], zero[4096] = {};
    memset(wbuf, 0xcd, sizeof(wbuf));
    ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE, 0, sizeof(wbuf), wbuf);

    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_DISCARD, 0, sizeof(wbuf), nullptr), 0);
    EXPECT_EQ(tgt.last_fallocate_mode, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE);
    ublk_dispatch_io(&tgt, UBLK_IO_OP_READ, 0, sizeof(rbuf), rbuf);
    EXPECT_EQ(memcmp(rbuf, zero, sizeof(rbuf)), 0);

    tgt.last_fallocate_mode = -1;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_WRITE_ZEROES, 0, 4096, nullptr), 0);
    EXPECT_EQ(tgt.last_fallocate_mode, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE);

    tgt.fallocate_ret = -1;
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_DISCARD, 0, 4096, nullptr), -EIO);
}

TEST(io_dispatch, unknown_op_is_rejected) {
    MemTarget tgt(4096);
    EXPECT_EQ(ublk_dispatch_io(&tgt, UBLK_IO_OP_ZONE_APPEND, 0, 0, nullptr), -ENOTSUP);
}

// ---------------------------------------------------------------------------
// cli parsing
// ---------------------------------------------------------------------------

static int parse(std::vector<const char *> args, UblkCliCmd &cmd) {
    args.insert(args.begin(), "overlaybd-ublk");
    return ublk_parse_cli((int)args.size(), (char **)args.data(), cmd);
}

TEST(cli, add_requires_existing_config) {
    UblkCliCmd cmd;
    EXPECT_NE(parse({"add", "--config", "/nonexistent/config.v1.json"}, cmd), 0);
    EXPECT_EQ(cmd.kind, UblkCliCmd::Kind::NONE);
}

TEST(cli, add_parses_options) {
    UblkCliCmd cmd;
    // use this test binary itself as an always-existing file path
    char self[] = "/proc/self/exe";
    ASSERT_EQ(parse({"add", "--config", self, "-n", "3", "--depth", "64", "--foreground"},
                    cmd),
              0);
    EXPECT_EQ(cmd.kind, UblkCliCmd::Kind::ADD);
    EXPECT_EQ(cmd.opts.dev_id, 3);
    EXPECT_EQ(cmd.opts.queue_depth, 64);
    EXPECT_TRUE(cmd.foreground);
    EXPECT_EQ(cmd.opts.image_config_path, self);
}

TEST(cli, add_defaults) {
    UblkCliCmd cmd;
    char self[] = "/proc/self/exe";
    ASSERT_EQ(parse({"add", "--config", self}, cmd), 0);
    EXPECT_EQ(cmd.opts.dev_id, -1);       // kernel allocates
    EXPECT_EQ(cmd.opts.queue_depth, 128); // documented default
    EXPECT_FALSE(cmd.foreground);
    EXPECT_TRUE(cmd.opts.service_config_path.empty());
    EXPECT_TRUE(cmd.opts.log_path.empty()); // default: shared log
}

TEST(cli, add_log_path) {
    UblkCliCmd cmd;
    char self[] = "/proc/self/exe";
    ASSERT_EQ(parse({"add", "--config", self, "--log-path", "/var/log/obd-ublk0.log"},
                    cmd),
              0);
    EXPECT_EQ(cmd.opts.log_path, "/var/log/obd-ublk0.log");
}

TEST(cli, add_instance_id) {
    UblkCliCmd cmd;
    char self[] = "/proc/self/exe";
    ASSERT_EQ(parse({"add", "--config", self, "--instance-id", "snap-42"}, cmd), 0);
    EXPECT_EQ(cmd.opts.instance_id, "snap-42");

    UblkCliCmd cmd2;
    ASSERT_EQ(parse({"add", "--config", self}, cmd2), 0);
    EXPECT_TRUE(cmd2.opts.instance_id.empty()); // default: auto slot
}

TEST(cli, del_requires_dev_id) {
    UblkCliCmd cmd;
    EXPECT_NE(parse({"del"}, cmd), 0);
    EXPECT_EQ(cmd.kind, UblkCliCmd::Kind::NONE);

    UblkCliCmd cmd2;
    ASSERT_EQ(parse({"del", "-n", "5"}, cmd2), 0);
    EXPECT_EQ(cmd2.kind, UblkCliCmd::Kind::DEL);
    EXPECT_EQ(cmd2.del_dev_id, 5);
    EXPECT_FALSE(cmd2.del_force); // default: refuse risky teardown

    UblkCliCmd cmd3;
    ASSERT_EQ(parse({"del", "-n", "5", "--force"}, cmd3), 0);
    EXPECT_TRUE(cmd3.del_force);
}

TEST(cli, list_and_missing_subcommand) {
    UblkCliCmd cmd;
    ASSERT_EQ(parse({"list"}, cmd), 0);
    EXPECT_EQ(cmd.kind, UblkCliCmd::Kind::LIST);

    UblkCliCmd cmd2;
    EXPECT_NE(parse({}, cmd2), 0); // subcommand is mandatory
    EXPECT_EQ(cmd2.kind, UblkCliCmd::Kind::NONE);
}

// ---------------------------------------------------------------------------
// config_patch: per-device cache dir rewriting (--cache-dir)
// ---------------------------------------------------------------------------

TEST(config_patch, rewrites_all_cache_dirs) {
    std::string base = R"({
        "logConfig": { "logLevel": 1 },
        "cacheConfig": { "cacheType": "file", "cacheDir": "/opt/overlaybd/registry_cache" },
        "gzipCacheConfig": { "enable": true, "cacheDir": "/opt/overlaybd/gzip_cache" }
    })";
    std::string out;
    ASSERT_EQ(ublk_patch_cache_dirs(base, "/var/cache/obd-dev0", out), 0);
    EXPECT_NE(out.find("/var/cache/obd-dev0/registry_cache"), std::string::npos);
    EXPECT_NE(out.find("/var/cache/obd-dev0/gzip_cache"), std::string::npos);
    EXPECT_EQ(out.find("/opt/overlaybd/registry_cache"), std::string::npos);
    EXPECT_EQ(out.find("/opt/overlaybd/gzip_cache"), std::string::npos);
    // unrelated fields survive the rewrite
    EXPECT_NE(out.find("\"cacheType\":\"file\""), std::string::npos);
    EXPECT_NE(out.find("\"logLevel\":1"), std::string::npos);
}

TEST(config_patch, legacy_config_without_cache_sections) {
    std::string out;
    ASSERT_EQ(ublk_patch_cache_dirs("{}", "/tmp/c", out), 0);
    // both the legacy field and the new-style section are covered
    EXPECT_NE(out.find("\"registryCacheDir\":\"/tmp/c/registry_cache\""),
              std::string::npos);
    EXPECT_NE(out.find("\"cacheConfig\""), std::string::npos);
    EXPECT_EQ(out.find("gzipCacheConfig"), std::string::npos); // section not invented
}

TEST(config_patch, rejects_invalid_json) {
    std::string out;
    EXPECT_NE(ublk_patch_cache_dirs("not json", "/tmp/c", out), 0);
    EXPECT_NE(ublk_patch_cache_dirs("[1,2]", "/tmp/c", out), 0); // array, not object
}

TEST(config_patch, image_cache_key_is_stable_hex16) {
    auto k1 = ublk_image_cache_key("/tmp/a/config.v1.json");
    auto k2 = ublk_image_cache_key("/tmp/a/config.v1.json");
    auto k3 = ublk_image_cache_key("/tmp/b/config.v1.json");
    EXPECT_EQ(k1, k2); // deterministic: same image -> same (warm) cache dir
    EXPECT_NE(k1, k3); // different images never share a dir
    EXPECT_EQ(k1.size(), 16u);
    EXPECT_EQ(k1.find_first_not_of("0123456789abcdef"), std::string::npos);
}

TEST(config_patch, detects_writable_upper) {
    // LSMT upper -> writable, must be mounted exclusively
    EXPECT_TRUE(ublk_config_has_upper(
        R"({"lowers":[],"upper":{"index":"/x/idx","data":"/x/data"}})"));
    // turboOCI-style upper
    EXPECT_TRUE(ublk_config_has_upper(R"({"upper":{"target":"/x/tgt"}})"));
    // read-only: lowers only / empty or pathless upper / invalid json
    EXPECT_FALSE(ublk_config_has_upper(R"({"lowers":[{"file":"/x/l0"}]})"));
    EXPECT_FALSE(ublk_config_has_upper(R"({"upper":{}})"));
    EXPECT_FALSE(ublk_config_has_upper(R"({"upper":{"index":""}})"));
    EXPECT_FALSE(ublk_config_has_upper("not json"));
}

// ---------------------------------------------------------------------------
// ublkd control protocol codec: pure JSON, no daemon needed
// ---------------------------------------------------------------------------
#include "../ublkd_protocol.h"

TEST(ublkd_protocol, parse_add_full_and_defaults) {
    UblkdAddRequest req;
    std::string err;
    ASSERT_EQ(ublkd_parse_add(
                  R"({"config":"/tmp/c.json","dev_id":3,"queue_depth":64,)"
                  R"("instance_id":"snap-1","future_field":true})",
                  req, err),
              0); // unknown fields ignored: forward compatibility
    EXPECT_EQ(req.config, "/tmp/c.json");
    EXPECT_EQ(req.dev_id, 3);
    EXPECT_EQ(req.queue_depth, 64);
    EXPECT_EQ(req.instance_id, "snap-1");

    UblkdAddRequest defaults;
    ASSERT_EQ(ublkd_parse_add(R"({"config":"/tmp/c.json"})", defaults, err), 0);
    EXPECT_EQ(defaults.dev_id, -1);       // kernel allocates
    EXPECT_EQ(defaults.queue_depth, 128); // CLI default kept
}

TEST(ublkd_protocol, parse_add_rejects_malformed) {
    UblkdAddRequest req;
    std::string err;
    EXPECT_EQ(ublkd_parse_add("not json", req, err), -1);
    EXPECT_EQ(ublkd_parse_add(R"({"dev_id":1})", req, err), -1); // no config
    EXPECT_EQ(ublkd_parse_add(R"({"config":""})", req, err), -1);
    EXPECT_EQ(ublkd_parse_add(R"({"config":"/c","queue_depth":0})", req, err), -1);
    EXPECT_EQ(ublkd_parse_add(R"({"config":"/c","dev_id":"x"})", req, err), -1);
    EXPECT_FALSE(err.empty());
}

TEST(ublkd_protocol, parse_del) {
    int id = -1;
    std::string err;
    ASSERT_EQ(ublkd_parse_del(R"({"dev_id":7})", id, err), 0);
    EXPECT_EQ(id, 7);
    EXPECT_EQ(ublkd_parse_del(R"({"dev_id":-1})", id, err), -1);
    EXPECT_EQ(ublkd_parse_del(R"({})", id, err), -1);
}

TEST(ublkd_protocol, parse_resize) {
    UblkdResizeRequest req;
    std::string err;
    ASSERT_EQ(ublkd_parse_resize(
                  R"({"dev_id":2,"size_gb":50,"resize_fs":true})", req, err),
              0);
    EXPECT_EQ(req.dev_id, 2);
    EXPECT_EQ(req.size_gb, 50UL);
    EXPECT_TRUE(req.resize_fs);

    UblkdResizeRequest defaults;
    ASSERT_EQ(ublkd_parse_resize(R"({"dev_id":0,"size_gb":1})", defaults, err), 0);
    EXPECT_FALSE(defaults.resize_fs); // default: block device only

    // malformed: no dev_id / no size / zero / absurd size / bad type
    EXPECT_EQ(ublkd_parse_resize(R"({"size_gb":10})", req, err), -1);
    EXPECT_EQ(ublkd_parse_resize(R"({"dev_id":0})", req, err), -1);
    EXPECT_EQ(ublkd_parse_resize(R"({"dev_id":0,"size_gb":0})", req, err), -1);
    EXPECT_EQ(ublkd_parse_resize(R"({"dev_id":0,"size_gb":99999999})", req, err), -1);
    EXPECT_EQ(ublkd_parse_resize(R"({"dev_id":0,"size_gb":1,"resize_fs":"y"})", req,
                                 err),
              -1);
}

TEST(ublkd_protocol, parse_acquire) {
    UblkdAcquireRequest req;
    std::string err;
    // mode defaults to shared
    ASSERT_EQ(ublkd_parse_acquire(R"({"config":"/tmp/c.json"})", req, err), 0);
    EXPECT_EQ(req.config, "/tmp/c.json");
    EXPECT_EQ(req.mode, "shared");

    UblkdAcquireRequest ex;
    ASSERT_EQ(ublkd_parse_acquire(
                  R"({"config":"/tmp/c.json","mode":"exclusive"})", ex, err),
              0);
    EXPECT_EQ(ex.mode, "exclusive");

    // malformed: no config / bad mode value / bad mode type / not json
    EXPECT_EQ(ublkd_parse_acquire(R"({"mode":"shared"})", req, err), -1);
    EXPECT_EQ(ublkd_parse_acquire(R"({"config":"/c","mode":"rw"})", req, err), -1);
    EXPECT_EQ(ublkd_parse_acquire(R"({"config":"/c","mode":1})", req, err), -1);
    EXPECT_EQ(ublkd_parse_acquire("nope", req, err), -1);
}

TEST(ublkd_protocol, acquire_release_responses) {
    auto acq = ublkd_msg_acquired(3, "/dev/ublkb3", "shared", 2);
    EXPECT_NE(acq.find(R"("mode":"shared")"), std::string::npos);
    EXPECT_NE(acq.find(R"("refcount":2)"), std::string::npos);
    EXPECT_NE(acq.find(R"("dev_id":3)"), std::string::npos);

    EXPECT_NE(ublkd_msg_released(1).find(R"("refcount":1)"), std::string::npos);
    // refcount 0 means the device was torn down by this release
    EXPECT_NE(ublkd_msg_released(0).find(R"("refcount":0)"), std::string::npos);
}

TEST(ublkd_protocol, responses_roundtrip) {
    EXPECT_EQ(ublkd_msg_ok(), R"({"ok":true})");
    EXPECT_NE(ublkd_msg_error("boom").find(R"("ok":false)"), std::string::npos);
    auto added = ublkd_msg_added(2, "/dev/ublkb2");
    EXPECT_NE(added.find(R"("dev_id":2)"), std::string::npos);
    EXPECT_NE(added.find("/dev/ublkb2"), std::string::npos);

    std::vector<UblkdDeviceInfo> devs(1);
    devs[0].dev_id = 0;
    devs[0].dev_path = "/dev/ublkb0";
    devs[0].config = "/tmp/c.json";
    devs[0].writable = true;
    devs[0].state = "running";
    devs[0].mode = "shared";
    devs[0].refcount = 3;
    auto list = ublkd_msg_list(devs);
    EXPECT_NE(list.find(R"("writable":true)"), std::string::npos);
    EXPECT_NE(list.find(R"("state":"running")"), std::string::npos);
    EXPECT_NE(list.find(R"("mode":"shared")"), std::string::npos);
    EXPECT_NE(list.find(R"("refcount":3)"), std::string::npos);

    auto ping_default = ublkd_msg_ping("1.0.0");
    EXPECT_NE(ping_default.find(R"("version":"1.0.0")"), std::string::npos);
    EXPECT_NE(ping_default.find(R"("recovery":"off")"), std::string::npos);

    auto ping_auto = ublkd_msg_ping("1.0.0", "auto");
    EXPECT_NE(ping_auto.find(R"("recovery":"auto")"), std::string::npos);
}

TEST(ublkd_protocol, parse_recover_valid_and_invalid) {
    UblkdRecoverRequest defaults;
    std::string err;
    ASSERT_EQ(ublkd_parse_recover(
                  R"({"dev_id":4,"config":"/tmp/rootfs.json","future":1})",
                  defaults, err),
              0);
    EXPECT_EQ(defaults.dev_id, 4);
    EXPECT_EQ(defaults.config, "/tmp/rootfs.json");
    EXPECT_EQ(defaults.mode, "exclusive");
    EXPECT_EQ(defaults.refcount, 1);
    EXPECT_EQ(defaults.timeout_sec, 0);

    UblkdRecoverRequest shared;
    ASSERT_EQ(ublkd_parse_recover(
                  R"({"dev_id":9,"config":"/tmp/ro.json","mode":"shared","refcount":3,"timeout_sec":90})",
                  shared, err),
              0);
    EXPECT_EQ(shared.dev_id, 9);
    EXPECT_EQ(shared.mode, "shared");
    EXPECT_EQ(shared.refcount, 3);
    EXPECT_EQ(shared.timeout_sec, 90);

    UblkdRecoverRequest bad;
    EXPECT_EQ(ublkd_parse_recover("not json", bad, err), -1);
    EXPECT_EQ(ublkd_parse_recover(R"({"config":"/tmp/c"})", bad, err), -1);
    EXPECT_EQ(ublkd_parse_recover(R"({"dev_id":-1,"config":"/tmp/c"})", bad, err), -1);
    EXPECT_EQ(ublkd_parse_recover(R"({"dev_id":1,"config":""})", bad, err), -1);
    EXPECT_EQ(ublkd_parse_recover(R"({"dev_id":1,"config":"/c","mode":"rw"})", bad, err), -1);
    EXPECT_EQ(ublkd_parse_recover(
                  R"({"dev_id":1,"config":"/c","mode":"exclusive","refcount":2})",
                  bad, err),
              -1);
    EXPECT_EQ(ublkd_parse_recover(
                  R"({"dev_id":1,"config":"/c","mode":"shared","refcount":0})",
                  bad, err),
              -1);
    EXPECT_EQ(ublkd_parse_recover(
                  R"({"dev_id":1,"config":"/c","timeout_sec":0})", bad, err),
              -1);
    EXPECT_EQ(ublkd_parse_recover(
                  R"({"dev_id":1,"config":"/c","timeout_sec":601})", bad, err),
              -1);
}

TEST(ublkd_protocol, parse_shutdown) {
    UblkdShutdownRequest req;
    std::string err;
    ASSERT_EQ(ublkd_parse_shutdown("", req, err), 0);
    EXPECT_FALSE(req.has_detach);

    ASSERT_EQ(ublkd_parse_shutdown("{}", req, err), 0);
    EXPECT_FALSE(req.has_detach);

    ASSERT_EQ(ublkd_parse_shutdown(R"({"detach":false})", req, err), 0);
    EXPECT_TRUE(req.has_detach);
    EXPECT_FALSE(req.detach);

    ASSERT_EQ(ublkd_parse_shutdown(R"({"detach":true})", req, err), 0);
    EXPECT_TRUE(req.has_detach);
    EXPECT_TRUE(req.detach);

    EXPECT_EQ(ublkd_parse_shutdown("bad", req, err), -1);
    EXPECT_EQ(ublkd_parse_shutdown(R"({"detach":"yes"})", req, err), -1);
}

// ---------------------------------------------------------------------------
// state_store: ublksrv_flags tagging & atomic tmp+rename device registry
// ---------------------------------------------------------------------------
#include "../state_store.h"

#include <cstdlib>
#include <dirent.h>
#include <fstream>
#include <unistd.h>

namespace {

std::string make_temp_dir() {
    char tmpl[] = "/tmp/ublkd-state-test-XXXXXX";
    char *dir = mkdtemp(tmpl);
    return dir != nullptr ? std::string(dir) : std::string();
}

void remove_dir_files(const std::string &dir) {
    DIR *dp = opendir(dir.c_str());
    if (dp != nullptr) {
        struct dirent *ent;
        while ((ent = readdir(dp)) != nullptr) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
                continue;
            unlink((dir + "/" + ent->d_name).c_str());
        }
        closedir(dp);
    }
    rmdir(dir.c_str());
}

} // namespace

TEST(state_store, owner_flags_isolation_and_low_bits_preserved) {
    uint64_t a1 = ublkd_make_owner_flags("/var/cache/instance-a");
    uint64_t a2 = ublkd_make_owner_flags("/var/cache/instance-a");
    uint64_t b = ublkd_make_owner_flags("/var/cache/instance-b");

    EXPECT_EQ(a1, a2);
    EXPECT_NE(a1, b);
    // Magic set in top 16 bits, lower 16 bits clear for libublksrv.
    EXPECT_EQ(a1 & UBLKD_FLAG_MAGIC_MASK, UBLKD_FLAG_MAGIC_VALUE);
    EXPECT_EQ(a1 & 0xFFFFULL, 0ULL);

    // Matching ignores lower 16 libublksrv bits.
    EXPECT_TRUE(ublkd_flags_match_owner(a1 | 0x6ULL, a1));
    EXPECT_FALSE(ublkd_flags_match_owner(b, a1));
    EXPECT_FALSE(ublkd_flags_match_owner(0, a1));
    EXPECT_FALSE(ublkd_flags_match_owner(a1, 0)); // invalid expected owner
}

TEST(state_store, serialize_and_parse_validation) {
    UblkdStateRecord in;
    in.dev_id = 12;
    in.config = "/var/lib/example/config.v1.json";
    in.config_sha256 =
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    in.mode = "shared";
    in.refcount = 4;
    in.queue_depth = 64;
    in.writable = false;
    in.created_at = 1764729600;

    std::string raw = ublkd_state_serialize(in);
    UblkdStateRecord out;
    std::string err;
    ASSERT_EQ(ublkd_state_parse(raw, out, err), 0) << err;
    EXPECT_EQ(out.version, UblkdStateRecord::CURRENT_VERSION);
    EXPECT_EQ(out.dev_id, 12);
    EXPECT_EQ(out.config, in.config);
    EXPECT_EQ(out.config_sha256, in.config_sha256);
    EXPECT_EQ(out.mode, "shared");
    EXPECT_EQ(out.refcount, 4);
    EXPECT_EQ(out.queue_depth, 64);
    EXPECT_FALSE(out.writable);
    EXPECT_EQ(out.created_at, 1764729600);

    // Reject invalid payloads.
    EXPECT_EQ(ublkd_state_parse("not json", out, err), -1);
    EXPECT_EQ(ublkd_state_parse(
                  R"({"version":99,"dev_id":1,"config":"/c","mode":"exclusive","refcount":1})",
                  out, err),
              -1);
    EXPECT_EQ(ublkd_state_parse(
                  R"({"version":1,"dev_id":1,"config":"/c","mode":"exclusive","refcount":2})",
                  out, err),
              -1);
    EXPECT_EQ(ublkd_state_parse(
                  R"({"version":1,"dev_id":1,"config":"","mode":"exclusive","refcount":1})",
                  out, err),
              -1);
    EXPECT_EQ(ublkd_state_parse(
                  R"({"version":1,"dev_id":-1,"config":"/c","mode":"exclusive","refcount":1})",
                  out, err),
              -1);
    EXPECT_EQ(ublkd_state_parse(
                  R"({"version":1,"dev_id":1,"config":"/c","config_sha256":"not-hex","mode":"exclusive","refcount":1})",
                  out, err),
              -1);
}

TEST(state_store, sha256_file_matches_fips_vectors) {
    std::string dir = make_temp_dir();
    ASSERT_FALSE(dir.empty());

    auto write_and_hash = [&](const std::string &name, const std::string &data) {
        std::string p = dir + "/" + name;
        std::ofstream f(p, std::ios::binary);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        f.close();
        std::string hex, err;
        EXPECT_EQ(ublkd_sha256_file(p, hex, err), 0) << err;
        return hex;
    };

    EXPECT_EQ(write_and_hash("empty", ""),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(write_and_hash("abc", "abc"),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(write_and_hash("two_blocks",
                             "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
              "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    std::string hex, err;
    EXPECT_EQ(ublkd_sha256_file(dir + "/missing", hex, err), -1);
    remove_dir_files(dir);
}

TEST(state_store, check_local_backing_classifies_missing_upper_and_config) {
    std::string dir = make_temp_dir();
    ASSERT_FALSE(dir.empty());

    auto write_file_str = [&](const std::string &path, const std::string &data) {
        std::ofstream f(path, std::ios::binary);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        f.close();
    };

    std::string sha, err;
    // Missing config file -> Missing (permanent).
    EXPECT_EQ(ublkd_check_local_backing(dir + "/nope.json", sha, err),
              UblkdLocalBackingStatus::Missing);

    // Invalid JSON -> Missing (permanent).
    std::string bad_cfg = dir + "/bad.json";
    write_file_str(bad_cfg, "not json");
    EXPECT_EQ(ublkd_check_local_backing(bad_cfg, sha, err),
              UblkdLocalBackingStatus::Missing);

    // RO config with remote digest lowers only -> OK.
    std::string ro_cfg = dir + "/ro.json";
    write_file_str(ro_cfg,
                   R"({"repoBlobUrl":"https://r/blobs","lowers":[{"digest":"sha256:abc","size":10,"file":")" +
                       dir + R"(/missing_pin"}]})");
    EXPECT_EQ(ublkd_check_local_backing(ro_cfg, sha, err),
              UblkdLocalBackingStatus::OK)
        << err;
    EXPECT_EQ(sha.size(), 64U);

    // Purely local lower (no digest) missing -> Missing.
    std::string local_lower_cfg = dir + "/local_lower.json";
    write_file_str(local_lower_cfg,
                   R"({"lowers":[{"file":")" + dir + R"(/absent_lower"}]})");
    EXPECT_EQ(ublkd_check_local_backing(local_lower_cfg, sha, err),
              UblkdLocalBackingStatus::Missing);

    // RW config with createIfMissing=true: both upper files present -> OK;
    // deleting either or both -> Missing (never silently recreated on recovery).
    std::string data_path = dir + "/writable_data";
    std::string index_path = dir + "/writable_index";
    write_file_str(data_path, "d");
    write_file_str(index_path, "i");
    std::string rw_cfg = dir + "/rw.json";
    write_file_str(rw_cfg,
                   R"({"upper":{"data":")" + data_path + R"(","index":")" + index_path +
                       R"(","createIfMissing":true,"vsize":1}})");
    EXPECT_EQ(ublkd_check_local_backing(rw_cfg, sha, err),
              UblkdLocalBackingStatus::OK)
        << err;

    unlink(data_path.c_str());
    EXPECT_EQ(ublkd_check_local_backing(rw_cfg, sha, err),
              UblkdLocalBackingStatus::Missing);

    // Uncommitted live-snapshot move: when BOTH <cfg>.snapshot and
    // <cfg>.snapshot.undo exist, missing upper.data is expected and deferred
    // to ImageFile::recover_pending_snapshot(). A single journal is not enough.
    std::string snap_journal = rw_cfg + ".snapshot";
    std::string undo_journal = rw_cfg + ".snapshot.undo";
    write_file_str(snap_journal, "{}");
    EXPECT_EQ(ublkd_check_local_backing(rw_cfg, sha, err),
              UblkdLocalBackingStatus::Missing);
    write_file_str(undo_journal, data_path + "\n" + dir + "/moved\n");
    EXPECT_EQ(ublkd_check_local_backing(rw_cfg, sha, err),
              UblkdLocalBackingStatus::OK)
        << err;
    unlink(snap_journal.c_str());
    unlink(undo_journal.c_str());

    unlink(index_path.c_str());
    EXPECT_EQ(ublkd_check_local_backing(rw_cfg, sha, err),
              UblkdLocalBackingStatus::Missing);

    // Lower file and dir are alternative candidates matching ImageFile::open_localfile():
    // valid file with absent dir -> OK; missing file with dir/overlaybd.commit -> OK;
    // empty dir with no commit/sealed candidate -> Missing.
    std::string lower_file = dir + "/layer.commit";
    write_file_str(lower_file, "x");
    std::string alt_file_cfg = dir + "/alt_file.json";
    write_file_str(alt_file_cfg,
                   R"({"lowers":[{"file":")" + lower_file + R"(","dir":")" + dir +
                       R"(/absent_dir"}]})");
    EXPECT_EQ(ublkd_check_local_backing(alt_file_cfg, sha, err),
              UblkdLocalBackingStatus::OK)
        << err;

    std::string layer_dir = dir + "/layer_dir";
    ASSERT_EQ(mkdir(layer_dir.c_str(), 0700), 0);
    std::string alt_dir_cfg = dir + "/alt_dir.json";
    write_file_str(alt_dir_cfg,
                   R"({"lowers":[{"file":")" + dir + R"(/missing_file","dir":")" +
                       layer_dir + R"("}]})");
    EXPECT_EQ(ublkd_check_local_backing(alt_dir_cfg, sha, err),
              UblkdLocalBackingStatus::Missing);
    write_file_str(layer_dir + "/overlaybd.commit", "c");
    EXPECT_EQ(ublkd_check_local_backing(alt_dir_cfg, sha, err),
              UblkdLocalBackingStatus::OK)
        << err;
    unlink((layer_dir + "/overlaybd.commit").c_str());
    rmdir(layer_dir.c_str());

    // turboOCI upper: gzipIndex is required when target is set.
    write_file_str(data_path, "d");
    write_file_str(index_path, "i");
    std::string target_path = dir + "/target.tar.gz";
    std::string gzip_idx = dir + "/target.gzip.idx";
    write_file_str(target_path, "t");
    std::string turbo_cfg = dir + "/turbo.json";
    write_file_str(turbo_cfg,
                   R"({"upper":{"data":")" + data_path + R"(","index":")" + index_path +
                       R"(","target":")" + target_path + R"(","gzipIndex":")" + gzip_idx +
                       R"("}})");
    EXPECT_EQ(ublkd_check_local_backing(turbo_cfg, sha, err),
              UblkdLocalBackingStatus::Missing);
    write_file_str(gzip_idx, "g");
    EXPECT_EQ(ublkd_check_local_backing(turbo_cfg, sha, err),
              UblkdLocalBackingStatus::OK)
        << err;

    remove_dir_files(dir);
}

TEST(state_store, pending_config_sha256_roundtrip_and_bytes_hash) {
    EXPECT_EQ(ublkd_sha256_bytes("abc"),
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    UblkdStateRecord rec;
    rec.dev_id = 3;
    rec.config = "/tmp/cfg.json";
    rec.config_sha256 =
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    rec.pending_config_sha256 =
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

    std::string json = ublkd_state_serialize(rec);
    EXPECT_NE(json.find("pending_config_sha256"), std::string::npos);

    UblkdStateRecord parsed;
    std::string err;
    ASSERT_EQ(ublkd_state_parse(json, parsed, err), 0) << err;
    EXPECT_EQ(parsed.config_sha256, rec.config_sha256);
    EXPECT_EQ(parsed.pending_config_sha256, rec.pending_config_sha256);

    rec.pending_config_sha256.clear();
    EXPECT_EQ(ublkd_state_serialize(rec).find("pending_config_sha256"),
              std::string::npos);

    std::string bad_json =
        R"({"version":1,"dev_id":3,"config":"/tmp/cfg.json","mode":"exclusive","refcount":1,"pending_config_sha256":"not-hex"})";
    EXPECT_EQ(ublkd_state_parse(bad_json, parsed, err), -1);
}

TEST(state_store, save_load_remove_and_corrupt_tolerance) {
    std::string dir = make_temp_dir();
    ASSERT_FALSE(dir.empty());

    UblkdStateStore store(dir + "/nested/state");
    std::string err;
    ASSERT_EQ(store.init(err), 0) << err;

    UblkdStateRecord r7;
    r7.dev_id = 7;
    r7.config = "/tmp/rootfs-7.json";
    r7.mode = "exclusive";
    r7.refcount = 1;
    r7.writable = true;

    UblkdStateRecord r2;
    r2.dev_id = 2;
    r2.config = "/tmp/ro-2.json";
    r2.mode = "shared";
    r2.refcount = 3;
    r2.writable = false;

    ASSERT_EQ(store.save(r7, err), 0) << err;
    ASSERT_EQ(store.save(r2, err), 0) << err;

    // Overwrite dev 2 with updated refcount.
    r2.refcount = 2;
    ASSERT_EQ(store.save(r2, err), 0) << err;

    // Inject corrupt, mismatched, temp, and stray entries.
    {
        std::ofstream(store.dir() + "/5.json") << "{broken json";
        std::ofstream(store.dir() + "/9.json")
            << R"({"version":1,"dev_id":10,"config":"/tmp/x.json","mode":"exclusive","refcount":1})";
        std::ofstream(store.dir() + "/.7.json.tmp.999") << "partial";
        std::ofstream(store.dir() + "/notes.txt") << "stray";
    }

    std::vector<UblkdStateRecord> loaded;
    std::vector<std::string> warnings;
    std::vector<int> skipped_ids;
    ASSERT_EQ(store.load_all(loaded, warnings, &skipped_ids), 0);
    ASSERT_EQ(loaded.size(), 2u);
    EXPECT_EQ(loaded[0].dev_id, 2);
    EXPECT_EQ(loaded[0].refcount, 2);
    EXPECT_EQ(loaded[1].dev_id, 7);
    EXPECT_TRUE(loaded[1].writable);
    EXPECT_EQ(warnings.size(), 3u); // corrupt 5.json, mismatched 9.json, stray notes.txt
    std::sort(skipped_ids.begin(), skipped_ids.end());
    ASSERT_EQ(skipped_ids.size(), 2u);
    EXPECT_EQ(skipped_ids[0], 5);
    EXPECT_EQ(skipped_ids[1], 9);

    UblkdStateRecord single;
    EXPECT_EQ(store.load(2, single, err), 0) << err;
    EXPECT_EQ(single.dev_id, 2);
    EXPECT_EQ(single.refcount, 2);
    EXPECT_EQ(store.load(99, single, err), 1); // absent
    EXPECT_EQ(store.load(5, single, err), -1); // corrupt
    EXPECT_EQ(store.load(9, single, err), -1); // dev_id mismatch

    ASSERT_EQ(store.remove(7, err), 0) << err;
    ASSERT_EQ(store.remove(7, err), 0) << err; // idempotent ENOENT
    ASSERT_EQ(store.load_all(loaded, warnings), 0);
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded[0].dev_id, 2);

    remove_dir_files(store.dir());
    rmdir((dir + "/nested").c_str());
    rmdir(dir.c_str());
}

