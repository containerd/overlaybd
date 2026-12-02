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

#include "../config.h"
#include "../overlaybd/utils/fs_utils.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

TEST(CliMode, rewrites_global_config) {
    ImageConfigNS::GlobalConfig conf;
    conf.Parse(R"({
        "cacheConfig": {"cacheType": "file", "cacheDir": "/opt/overlaybd/registry_cache"},
        "registryCacheDir": "/opt/overlaybd/registry_cache",
        "gzipCacheConfig": {"enable": true, "cacheDir": "/opt/overlaybd/gzip_cache"},
        "logConfig": {"logLevel": 1, "logPath": "/var/log/overlaybd.log"},
        "logPath": "/var/log/overlaybd.log",
        "auditPath": "/var/log/overlaybd-audit.log",
        "download": {"enable": true, "delay": 600},
        "serviceConfig": {"enable": true, "address": "http://127.0.0.1:9862"},
        "exporterConfig": {"enable": true, "port": 9863},
        "prefetchConfig": {"concurrency": 16},
        "p2pConfig": {"enable": true, "address": "http://localhost:9731/accelerator"},
        "credentialConfig": {"mode": "file", "path": "/opt/overlaybd/cred.json"}
    })");
    ASSERT_FALSE(conf.HasParseError());

    ImageConfigNS::apply_cli_mode(conf, "/ws");

    EXPECT_EQ(std::string(conf["cacheConfig"]["cacheDir"].GetString()), "/ws/registry_cache");
    EXPECT_EQ(std::string(conf["registryCacheDir"].GetString()), "/ws/registry_cache");
    EXPECT_EQ(std::string(conf["gzipCacheConfig"]["cacheDir"].GetString()), "/ws/gzip_cache");
    EXPECT_EQ(std::string(conf["logConfig"]["logPath"].GetString()), "/ws/overlaybd.log");
    EXPECT_EQ(std::string(conf["logPath"].GetString()), "/ws/overlaybd.log");
    EXPECT_EQ(std::string(conf["auditPath"].GetString()), "/ws/audit.log");
    EXPECT_FALSE(conf["download"]["enable"].GetBool());
    EXPECT_FALSE(conf["serviceConfig"]["enable"].GetBool());
    EXPECT_FALSE(conf["exporterConfig"]["enable"].GetBool());
    EXPECT_FALSE(conf["prefetchConfig"]["enable"].GetBool());
    EXPECT_EQ(conf["prefetchConfig"]["concurrency"].GetInt(), 16);
    EXPECT_TRUE(conf["p2pConfig"]["enable"].GetBool());
    EXPECT_EQ(std::string(conf["credentialConfig"]["path"].GetString()),
              "/opt/overlaybd/cred.json");
}

TEST(CliMode, creates_missing_options) {
    ImageConfigNS::GlobalConfig conf;
    conf.Parse("{}");
    ASSERT_FALSE(conf.HasParseError());

    ImageConfigNS::apply_cli_mode(conf, "/ws");

    EXPECT_EQ(std::string(conf["cacheConfig"]["cacheDir"].GetString()), "/ws/registry_cache");
    EXPECT_EQ(std::string(conf["logConfig"]["logPath"].GetString()), "/ws/overlaybd.log");
    EXPECT_EQ(std::string(conf["auditPath"].GetString()), "/ws/audit.log");
    EXPECT_FALSE(conf["prefetchConfig"]["enable"].GetBool());
    EXPECT_FALSE(conf["download"]["enable"].GetBool());
    EXPECT_FALSE(conf["serviceConfig"]["enable"].GetBool());
    EXPECT_FALSE(conf["exporterConfig"]["enable"].GetBool());
    EXPECT_EQ(std::string(conf["gzipCacheConfig"]["cacheDir"].GetString()), "/ws/gzip_cache");
}

TEST(CliMode, rewrites_image_config) {
    ImageConfigNS::ImageConfig cfg;
    cfg.Parse(R"({
        "repoBlobUrl": "http://registry/v2/foo/blobs",
        "resultFile": "/tmp/original_result",
        "download": {"enable": true, "maxMBps": 100},
        "recordTracePath": "/tmp/trace",
        "lowers": [],
        "upper": {"index": "/tmp/index", "data": "/tmp/data"}
    })");
    ASSERT_FALSE(cfg.HasParseError());

    ImageConfigNS::apply_cli_mode(cfg, "/ws");

    EXPECT_EQ(std::string(cfg["resultFile"].GetString()), "/ws/result");
    EXPECT_FALSE(cfg["download"]["enable"].GetBool());
    EXPECT_TRUE(cfg.HasMember("recordTracePath"));
    EXPECT_EQ(std::string(cfg["upper"]["data"].GetString()), "/tmp/data");
}

TEST(CliMode, always_sets_result_file) {
    ImageConfigNS::ImageConfig cfg;
    cfg.Parse(R"({"lowers": [], "upper": {}})");
    ASSERT_FALSE(cfg.HasParseError());

    ImageConfigNS::apply_cli_mode(cfg, "/ws");

    EXPECT_EQ(std::string(cfg["resultFile"].GetString()), "/ws/result");
}

TEST(CliMode, forces_non_bool_daemon_only_option_to_false) {
    ImageConfigNS::GlobalConfig conf;
    conf.Parse(R"({"prefetchConfig": {"enable": "yes", "concurrency": 8}})");
    ASSERT_FALSE(conf.HasParseError());

    ImageConfigNS::apply_cli_mode(conf, "/ws");

    ASSERT_TRUE(conf["prefetchConfig"]["enable"].IsBool());
    EXPECT_FALSE(conf["prefetchConfig"]["enable"].GetBool());
    EXPECT_FALSE(conf.prefetchConfig().enable());
    EXPECT_EQ(conf["prefetchConfig"]["concurrency"].GetInt(), 8);
}

TEST(CliMode, keeps_legacy_log_level) {
    ImageConfigNS::GlobalConfig conf;
    conf.Parse(R"({"logLevel": 3})");
    ASSERT_FALSE(conf.HasParseError());

    ImageConfigNS::apply_cli_mode(conf, "/ws");

    ASSERT_TRUE(conf["logConfig"].HasMember("logLevel"));
    EXPECT_EQ(conf["logConfig"]["logLevel"].GetUint(), 3u);
    EXPECT_EQ(conf.logConfig().logLevel(), 3u);
}

TEST(CliMode, keeps_log_config_level) {
    ImageConfigNS::GlobalConfig conf;
    conf.Parse(
        R"({"logLevel": 3, "logConfig": {"logLevel": 2, "logPath": "/var/log/overlaybd.log"}})");
    ASSERT_FALSE(conf.HasParseError());

    ImageConfigNS::apply_cli_mode(conf, "/ws");

    EXPECT_EQ(conf.logConfig().logLevel(), 2u);
}

TEST(CliMode, overrides_nested_log_level_for_legacy_config) {
    ImageConfigNS::GlobalConfig conf;
    conf.Parse(R"({"logLevel": 3, "logConfig": {"logPath": "", "logLevel": 0}})");
    ASSERT_FALSE(conf.HasParseError());

    ImageConfigNS::apply_cli_mode(conf, "/ws");

    EXPECT_EQ(conf.logConfig().logLevel(), 3u);
}

TEST(CliMode, uses_default_legacy_log_level) {
    ImageConfigNS::GlobalConfig conf;
    conf.Parse(R"({"logConfig": {"logPath": "", "logLevel": 0}})");
    ASSERT_FALSE(conf.HasParseError());

    ImageConfigNS::apply_cli_mode(conf, "/ws");

    EXPECT_EQ(conf.logConfig().logLevel(), 1u);
}

TEST(CliMode, removes_duplicate_paths) {
    ImageConfigNS::GlobalConfig conf;
    conf.Parse(R"({"cacheConfig": {"cacheDir": "/old", "cacheDir": "/older"}})");
    ASSERT_FALSE(conf.HasParseError());

    ImageConfigNS::apply_cli_mode(conf, "/ws");

    int count = 0;
    for (auto &member : conf["cacheConfig"].GetObject()) {
        if (std::string(member.name.GetString()) == "cacheDir") {
            count++;
            EXPECT_EQ(std::string(member.value.GetString()), "/ws/registry_cache");
        }
    }
    EXPECT_EQ(count, 1);
}

TEST(CliMode, ignores_non_object_config) {
    ImageConfigNS::GlobalConfig conf;
    conf.Parse("null");
    ASSERT_FALSE(conf.HasParseError());

    ImageConfigNS::apply_cli_mode(conf, "/ws");

    EXPECT_TRUE(conf.IsNull());
}

TEST(CliMode, writes_json_after_closing) {
    char path[] = "/tmp/cli_mode_test_XXXXXX";
    int fd = ::mkstemp(path);
    ASSERT_GE(fd, 0);
    ::close(fd);

    ConfigUtils::Document doc;
    doc.Parse(R"({"a": 1})");
    ASSERT_FALSE(doc.HasParseError());
    EXPECT_EQ(ConfigUtils::write_json(doc, path), 0);

    ConfigUtils::Document read;
    EXPECT_EQ(ConfigUtils::load_json(path, read), 0);
    EXPECT_EQ(read["a"].GetInt(), 1);
    ::unlink(path);
}

static void create_file(const std::string &path) {
    int fd = ::open(path.c_str(), O_CREAT | O_WRONLY, 0600);
    ASSERT_GE(fd, 0);
    ::close(fd);
}

TEST(FsUtils, rm_rf_removes_tree_without_following_symlinks) {
    char base[] = "/tmp/fs_utils_test_XXXXXX";
    ASSERT_NE(::mkdtemp(base), nullptr);
    std::string root(base);
    std::string ws = root + "/ws";
    std::string outside = root + "/outside";
    ASSERT_EQ(::mkdir(ws.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir(outside.c_str(), 0700), 0);
    create_file(outside + "/keep");
    ASSERT_EQ(::mkdir((ws + "/sub").c_str(), 0700), 0);
    create_file(ws + "/sub/file");
    ASSERT_EQ(::symlink(outside.c_str(), (ws + "/link").c_str()), 0);

    ASSERT_EQ(rm_rf(ws), 0);
    struct stat st;
    EXPECT_NE(::lstat(ws.c_str(), &st), 0);
    EXPECT_EQ(::lstat((outside + "/keep").c_str(), &st), 0);
    rm_rf(root);
}

TEST(FsUtils, rm_rf_contents_clears_held_directory) {
    char base[] = "/tmp/fs_utils_test_XXXXXX";
    ASSERT_NE(::mkdtemp(base), nullptr);
    std::string root(base);
    create_file(root + "/a");
    ASSERT_EQ(::mkdir((root + "/b").c_str(), 0700), 0);
    create_file(root + "/b/c");

    int fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY);
    ASSERT_GE(fd, 0);
    EXPECT_EQ(rm_rf_contents(fd), 0);
    ::close(fd);

    struct stat st;
    EXPECT_NE(::lstat((root + "/a").c_str(), &st), 0);
    EXPECT_NE(::lstat((root + "/b").c_str(), &st), 0);
    rm_rf(root);
}
