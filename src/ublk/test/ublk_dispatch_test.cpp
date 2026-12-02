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
    rapidjson::Document doc;
    doc.Parse(R"({
        "logConfig": { "logLevel": 1 },
        "cacheConfig": { "cacheType": "file", "cacheDir": "/opt/overlaybd/registry_cache" },
        "gzipCacheConfig": { "enable": true, "cacheDir": "/opt/overlaybd/gzip_cache" }
    })");
    ASSERT_FALSE(doc.HasParseError());
    ASSERT_EQ(ublk_patch_cache_dirs(doc, "/var/cache/obd-dev0"), 0);
    EXPECT_STREQ(doc["cacheConfig"]["cacheDir"].GetString(),
                 "/var/cache/obd-dev0/registry_cache");
    EXPECT_STREQ(doc["registryCacheDir"].GetString(),
                 "/var/cache/obd-dev0/registry_cache");
    EXPECT_STREQ(doc["gzipCacheConfig"]["cacheDir"].GetString(),
                 "/var/cache/obd-dev0/gzip_cache");
    // unrelated fields survive the rewrite
    EXPECT_STREQ(doc["cacheConfig"]["cacheType"].GetString(), "file");
    EXPECT_EQ(doc["logConfig"]["logLevel"].GetInt(), 1);
}

TEST(config_patch, legacy_config_without_cache_sections) {
    rapidjson::Document doc;
    doc.Parse("{}");
    ASSERT_FALSE(doc.HasParseError());
    ASSERT_EQ(ublk_patch_cache_dirs(doc, "/tmp/c"), 0);
    // both the legacy field and the new-style section are covered
    EXPECT_STREQ(doc["registryCacheDir"].GetString(), "/tmp/c/registry_cache");
    EXPECT_STREQ(doc["cacheConfig"]["cacheDir"].GetString(), "/tmp/c/registry_cache");
    EXPECT_FALSE(doc.HasMember("gzipCacheConfig")); // section not invented
}

TEST(config_patch, rejects_non_object) {
    rapidjson::Document null_doc;
    EXPECT_NE(ublk_patch_cache_dirs(null_doc, "/tmp/c"), 0);
    rapidjson::Document array_doc;
    array_doc.Parse("[1,2]");
    ASSERT_FALSE(array_doc.HasParseError());
    EXPECT_NE(ublk_patch_cache_dirs(array_doc, "/tmp/c"), 0);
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
}

