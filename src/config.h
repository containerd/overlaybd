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

#include <string>
#include <vector>
#include "version.h"
#include "overlaybd/utils/config_utils.h"

namespace ImageConfigNS {
const uint32_t IOENGINE_IOURING = 3;
const uint32_t IOENGINE_IOURING_DIRECT = 4;

inline bool is_iouring_ioengine(uint32_t ioengine) {
    return ioengine == IOENGINE_IOURING || ioengine == IOENGINE_IOURING_DIRECT;
}

const int MAX_LAYER_CNT = 256;

struct LayerConfig : public ConfigUtils::Config {
    APPCFG_CLASS;

    APPCFG_PARA(gzipIndex, std::string, "");
    APPCFG_PARA(file, std::string, "");
    APPCFG_PARA(targetFile, std::string, "");
    APPCFG_PARA(dir, std::string, "");
    APPCFG_PARA(digest, std::string, "");
    APPCFG_PARA(targetDigest, std::string, "");
    APPCFG_PARA(size, uint64_t, 0);

    static bool is_valid(rapidjson::Value &v) {
        using ConfigUtils::FieldType;
        return ConfigUtils::HasValidFields(
            v, {{"gzipIndex", FieldType::String},    {"file", FieldType::String},
                {"targetFile", FieldType::String},  {"dir", FieldType::String},
                {"digest", FieldType::String},      {"targetDigest", FieldType::String},
                {"size", FieldType::Uint64}});
    }
    bool is_valid() { return is_valid(*this); }
};

struct UpperConfig : public ConfigUtils::Config {
    APPCFG_CLASS;

    APPCFG_PARA(index, std::string, "");
    APPCFG_PARA(data, std::string, "");
    APPCFG_PARA(target, std::string, "");
    APPCFG_PARA(gzipIndex, std::string, "");
    APPCFG_PARA(createIfMissing, bool, false);
    APPCFG_PARA(vsize, uint64_t, 0);
    APPCFG_PARA(rwType, std::string, "");

    static bool is_valid(rapidjson::Value &v) {
        using ConfigUtils::FieldType;
        if (!ConfigUtils::HasValidFields(v, {{"index", FieldType::String},
                                             {"data", FieldType::String},
                                             {"target", FieldType::String},
                                             {"gzipIndex", FieldType::String},
                                             {"createIfMissing", FieldType::Bool},
                                             {"vsize", FieldType::Uint64},
                                             {"rwType", FieldType::String}}))
            return false;
        if (v.HasMember("createIfMissing") && v["createIfMissing"].GetBool()) {
            if (!v.HasMember("data") || v["data"].GetStringLength() == 0 ||
                !v.HasMember("index") || v["index"].GetStringLength() == 0)
                return false;
        }
        return true;
    }
    bool is_valid() { return is_valid(*this); }
};

struct DownloadConfig : public ConfigUtils::Config {
    APPCFG_CLASS;

    APPCFG_PARA(enable, bool, false);
    APPCFG_PARA(delay, int, 300);
    APPCFG_PARA(delayExtra, int, 30);
    APPCFG_PARA(maxMBps, int, 100);
    APPCFG_PARA(tryCnt, int, 5);
    APPCFG_PARA(blockSize, uint32_t, 262144);

    static bool is_valid(rapidjson::Value &v) {
        using ConfigUtils::FieldType;
        return ConfigUtils::HasValidFields(v, {{"enable", FieldType::Bool},
                                               {"delay", FieldType::Int},
                                               {"delayExtra", FieldType::Int},
                                               {"maxMBps", FieldType::Int},
                                               {"tryCnt", FieldType::Int},
                                               {"blockSize", FieldType::Uint}});
    }
    bool is_valid() { return is_valid(*this); }
};

struct ImageConfig : public ConfigUtils::Config {
    APPCFG_CLASS;

    APPCFG_PARA(repoBlobUrl, std::string, "");
    APPCFG_PARA(lowers, std::vector<LayerConfig>);
    APPCFG_PARA(upper, UpperConfig);
    APPCFG_PARA(resultFile, std::string, "");
    APPCFG_PARA(download, DownloadConfig);
    APPCFG_PARA(accelerationLayer, bool, false);
    APPCFG_PARA(recordTracePath, std::string, "");
    APPCFG_PARA(block4k, bool, true);

    static bool is_valid(rapidjson::Value &v) {
        using ConfigUtils::FieldType;
        if (!ConfigUtils::HasValidFields(v, {{"repoBlobUrl", FieldType::String},
                                             {"resultFile", FieldType::String},
                                             {"accelerationLayer", FieldType::Bool},
                                             {"recordTracePath", FieldType::String},
                                             {"block4k", FieldType::Bool}}))
            return false;
        if (v.HasMember("lowers")) {
            auto &lowers = v["lowers"];
            if (!lowers.IsArray())
                return false;
            for (auto &l : lowers.GetArray())
                if (!LayerConfig::is_valid(l))
                    return false;
        }
        if (v.HasMember("upper") && !UpperConfig::is_valid(v["upper"]))
            return false;
        if (v.HasMember("download") && !DownloadConfig::is_valid(v["download"]))
            return false;
        return true;
    }
    bool is_valid() { return is_valid(*this); }
};

struct P2PConfig : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(enable, bool, false);
    APPCFG_PARA(address, std::string, "http://localhost:9731/accelerator");
};

struct GzipCacheConfig : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(enable, bool, false);
    APPCFG_PARA(cacheDir, std::string, "/opt/overlaybd/gzip_cache");
    APPCFG_PARA(cacheSizeGB, uint32_t, 4);
    APPCFG_PARA(refillSize, uint32_t, 1024 * 1024);
};

struct ExporterConfig : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(enable, bool, false);
    APPCFG_PARA(uriPrefix, std::string, "/metrics");
    APPCFG_PARA(port, int, 9863);
    APPCFG_PARA(updateInterval, uint64_t, 60UL * 1000 * 1000);
};

struct CredentialConfig : public ConfigUtils::Config {
    APPCFG_CLASS
    APPCFG_PARA(mode, std::string, "");
    APPCFG_PARA(path, std::string, "");
    APPCFG_PARA(timeout, int, 1);
    APPCFG_PARA(client_cert_path, std::string, "");
    APPCFG_PARA(client_key_path, std::string, "");
    APPCFG_PARA(server_ca_path, std::string, "");
};

struct CacheConfig : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(cacheType, std::string, "");
    APPCFG_PARA(cacheDir, std::string, "/opt/overlaybd/registry_cache");
    APPCFG_PARA(cacheSizeGB, uint32_t, 4);
    APPCFG_PARA(refillSize, uint32_t, 262144);
    APPCFG_PARA(blockSize, uint32_t, 65536);
};

struct LogConfig : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(logLevel, uint32_t, 1);
    APPCFG_PARA(logPath, std::string, "");
    APPCFG_PARA(logSizeMB, uint32_t, 10);
    APPCFG_PARA(logRotateNum, int, 3);
};

struct PrefetchConfig : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(enable, bool, true);
    APPCFG_PARA(concurrency, int, 16);
};

struct CertConfig : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(certFile, std::string, "");
    APPCFG_PARA(keyFile, std::string, "");
};

struct ServiceConfig : public ConfigUtils::Config {
    APPCFG_CLASS
    APPCFG_PARA(enable, bool, false);
    APPCFG_PARA(address, std::string, "http://127.0.0.1:9862");
};

struct GlobalConfig : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(registryCacheDir, std::string, "/opt/overlaybd/registry_cache");
    APPCFG_PARA(credentialFilePath, std::string, "/opt/overlaybd/cred.json");
    APPCFG_PARA(credentialConfig, CredentialConfig)
    APPCFG_PARA(registryCacheSizeGB, uint32_t, 4);
    APPCFG_PARA(ioEngine, uint32_t, 0);
    APPCFG_PARA(cacheType, std::string, "file");
    APPCFG_PARA(logLevel, uint32_t, 1);
    APPCFG_PARA(logPath, std::string, "/var/log/overlaybd.log");
    APPCFG_PARA(download, DownloadConfig);
    APPCFG_PARA(enableAudit, bool, true);
    APPCFG_PARA(workpoolSize, uint32_t, 8);
    APPCFG_PARA(ublkThreadPoolSize, uint32_t, 64);
    APPCFG_PARA(p2pConfig, P2PConfig);
    APPCFG_PARA(exporterConfig, ExporterConfig);
    APPCFG_PARA(auditPath, std::string, "/var/log/overlaybd-audit.log");
    APPCFG_PARA(registryFsVersion, std::string, "v2");
    APPCFG_PARA(cacheConfig, CacheConfig);
    APPCFG_PARA(gzipCacheConfig, GzipCacheConfig);
    APPCFG_PARA(logConfig, LogConfig);
    APPCFG_PARA(prefetchConfig, PrefetchConfig);
    APPCFG_PARA(certConfig, CertConfig);
    APPCFG_PARA(userAgent, std::string, OVERLAYBD_VERSION);
    APPCFG_PARA(serviceConfig, ServiceConfig);
};

inline void apply_cli_mode(GlobalConfig &conf, const std::string &workspace) {
    if (!conf.IsObject())
        return;
    // The compatibility branch in ImageService::read_global_config_and_set()
    // reads the top-level logLevel only while logConfig.logPath is empty.
    bool legacy_log = !conf.HasMember("logConfig") || !conf["logConfig"].IsObject() ||
                      !conf["logConfig"].HasMember("logPath") ||
                      !conf["logConfig"]["logPath"].IsString() ||
                      conf["logConfig"]["logPath"].GetStringLength() == 0;
    static const ConfigUtils::DaemonOnly kDisable[] = {
        {"/prefetchConfig/enable"},
        {"/download/enable"},
        {"/serviceConfig/enable"},
        {"/exporterConfig/enable"},
    };
    static const ConfigUtils::WorkspacePath kPaths[] = {
        {"/cacheConfig/cacheDir", "registry_cache"},
        {"/registryCacheDir", "registry_cache"},
        {"/gzipCacheConfig/cacheDir", "gzip_cache"},
        {"/logConfig/logPath", "overlaybd.log"},
        {"/logPath", "overlaybd.log"},
        {"/auditPath", "audit.log"},
    };
    ConfigUtils::apply_daemon_only(conf, kDisable, sizeof(kDisable) / sizeof(kDisable[0]));
    ConfigUtils::apply_workspace_paths(conf, kPaths, sizeof(kPaths) / sizeof(kPaths[0]),
                                       workspace);
    if (legacy_log) {
        // Effective legacy level: the top-level value or its default of 1.
        uint32_t level = 1;
        if (conf.HasMember("logLevel") && conf["logLevel"].IsUint())
            level = conf["logLevel"].GetUint();
        auto &alloc = conf.GetAllocator();
        auto &log_config = conf["logConfig"];
        while (log_config.RemoveMember("logLevel")) {
        }
        rapidjson::Value value(level);
        log_config.AddMember("logLevel", value, alloc);
    }
}

inline void apply_cli_mode(ImageConfig &conf, const std::string &workspace) {
    if (!conf.IsObject())
        return;
    static const ConfigUtils::DaemonOnly kDisable[] = {
        {"/download/enable"},
    };
    static const ConfigUtils::WorkspacePath kPaths[] = {
        {"/resultFile", "result"},
    };
    ConfigUtils::apply_daemon_only(conf, kDisable, sizeof(kDisable) / sizeof(kDisable[0]));
    ConfigUtils::apply_workspace_paths(conf, kPaths, sizeof(kPaths) / sizeof(kPaths[0]),
                                       workspace);
}

struct AuthConfig : public ConfigUtils::Config {
    APPCFG_CLASS
    APPCFG_PARA(auths, ConfigUtils::Document);
};

struct ImageAuthResponse : public ConfigUtils::Config {
    APPCFG_CLASS

    APPCFG_PARA(traceId, std::string, "");
	APPCFG_PARA(success, bool, false);
	APPCFG_PARA(data, AuthConfig);
};


} // namespace ImageConfigNS
