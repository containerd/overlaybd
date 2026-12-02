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

#include <gtest/gtest.h>
#include "photon/common/alog.h"
#include "photon/thread/thread.h"
#include "photon/net/http/server.h"
#include "photon/net/socket.h"
#include "photon/photon.h"
#include "photon/net/http/url.h"
#include "photon/net/socket.h"
#include "photon/io/fd-events.h"
#include "photon/net/curl.h"
#include "../version.h"
#include <photon/net/http/client.h>
#include <photon/fs/localfs.h>

#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/vfs.h>
#include <algorithm>
#include <fstream>
#include <memory>
#include <thread>
#include <photon/thread/thread11.h>

#include "../image_service.cpp"
#include "../image_service.h"
#include "../image_file.h"
#include "../tools/comm_func.h"
#include "../overlaybd/lsmt/file.h"

char *test_ua = nullptr;

photon::net::ISocketServer *new_server(std::string ip, uint16_t port) {
    auto server = photon::net::new_tcp_socket_server();
    server->timeout(1000UL*1000);
    server->setsockopt<int>(SOL_SOCKET, SO_REUSEPORT, 1);
    server->bind(port, photon::net::IPAddr(ip.c_str()));
    server->listen();
    server->set_handler(nullptr);
    server->start_loop();
    return server;
}

TEST(ImageTest, AccelerateURL) {
    auto server = new_server("127.0.0.1", 64208);
    DEFER(delete server);

    EXPECT_EQ(check_accelerate_url("https://127.0.0.1:64208"), true);
    EXPECT_EQ(check_accelerate_url("https://localhost:64208/accelerate"), true);
    EXPECT_EQ(check_accelerate_url("https://127.0.0.1:64208/accelerate"), true);

    EXPECT_EQ(check_accelerate_url("aaa"), false);
    EXPECT_EQ(check_accelerate_url("https://localhost:64209/accelerate"), false);
    EXPECT_EQ(check_accelerate_url("https://127.0.0.1:64209/accelerate"), false);

}


int request_metrics() {
      auto request = new photon::net::cURL();
    DEFER({ delete request; });

    auto request_url = "localhost:9863/metrics";
    LOG_INFO("request url: `", request_url);
    photon::net::StringWriter writer;
    auto ret = request->GET(request_url, &writer, (int64_t)1000000);
    if (ret != 200) {
        LOG_ERRNO_RETURN(0, -1, "connect to exporter failed. http response code: `", ret);
    }
    LOG_INFO("response: `", writer.string);
    return 0;
}

TEST(ImageTest, failover) {
    system("mkdir -p /tmp/overlaybd /var/log");
    system("echo \'{\"enableAudit\":false,\"logPath\":\"\",\"p2pConfig\":{\"enable\":true,\"address\":\"localhost:64210\"}}\'>/tmp/overlaybd/config.json");
    ImageService *is = create_image_service("/tmp/overlaybd/config.json");
    is->enable_acceleration();
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.srcfs);

    auto server = new_server("127.0.0.1", 64210);
    is->enable_acceleration();
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.srcfs);

    delete server;
    is->enable_acceleration();
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.srcfs);
    EXPECT_NE(request_metrics(), 0);

    delete is;
}


TEST(ImageTest, enableMetrics) {
    system("mkdir -p /tmp/overlaybd /var/log");
    system("echo \'{\"enableAudit\":false,\"logPath\":\"\",\"p2pConfig\":{\"enable\":true,\"address\":\"localhost:64210\"}, \"exporterConfig\": {\"enable\": true}}\'>/tmp/overlaybd/config.json");
    ImageService *is = create_image_service("/tmp/overlaybd/config.json");
    is->enable_acceleration();
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.srcfs);
    EXPECT_EQ(request_metrics(), 0);

    auto server = new_server("127.0.0.1", 64210);
    is->enable_acceleration();
    EXPECT_NE(is->global_fs.remote_fs, is->global_fs.cached_fs);
    EXPECT_EQ(is->global_fs.remote_fs, is->global_fs.srcfs);
    EXPECT_EQ(request_metrics(), 0);

    delete server;
    delete is;
}


int ua_check_handler(void*, photon::net::http::Request &req, photon::net::http::Response &resp, std::string_view) {
    auto ua = req.headers["User-Agent"];
    LOG_DEBUG(VALUE(ua));
    EXPECT_EQ(ua, test_ua);
    resp.set_result(200);
    LOG_INFO("expected UA: `", test_ua);
    std::string str = "success";
    resp.headers.content_length(7);
    resp.write((void*)str.data(), str.size());
    return 0;
}


TEST(http_client, user_agent) {
    auto tcpserver = photon::net::new_tcp_socket_server();
    DEFER(delete tcpserver);
    tcpserver->bind(18731);
    tcpserver->listen();
    auto server = photon::net::http::new_http_server();
    DEFER(delete server);
    server->add_handler({nullptr, &ua_check_handler});
    tcpserver->set_handler(server->get_connection_handler());
    tcpserver->start_loop();

    test_ua = "mytestUA";

    std::string target_get = "http://localhost:18731/file";
    auto client = photon::net::http::new_http_client();
    client->set_user_agent(test_ua);
    DEFER(delete client);
    auto op = client->new_operation(photon::net::http::Verb::GET, target_get);
    DEFER(client->destroy_operation(op));
    op->req.headers.content_length(0);
    client->call(op);
    EXPECT_EQ(op->status_code, 200);
    std::string buf;
    buf.resize(op->resp.headers.content_length());
    op->resp.read((void*)buf.data(), op->resp.headers.content_length());
    LOG_DEBUG(VALUE(buf));
    EXPECT_EQ(true, buf == "success");
}

class DevIDGetTest : public ::testing::Test {
public:
    virtual void SetUp() override {}
    virtual void TearDown() override {}
};

TEST_F(DevIDGetTest, get_dev_id) {
    std::string config_path, dev_id;
    parse_config_and_dev_id("path/to/config.v1.json;123", config_path, dev_id);
    EXPECT_EQ(config_path, "path/to/config.v1.json");
    EXPECT_EQ(dev_id, "123");

    parse_config_and_dev_id("path/to/config.v1.json", config_path, dev_id);
    EXPECT_EQ(config_path, "path/to/config.v1.json");
    EXPECT_EQ(dev_id, "");
}

class DevIDRegisterTest : public DevIDGetTest {
public:
    ImageService *imgservice;
    const std::string test_dir = "/tmp/overlaybd";
    const std::string global_config_path = test_dir + "/global_config.json";
    const std::string image_config_path = test_dir + "/image_config.json";
    std::string global_config_content = R"delimiter({
    "enableAudit": false,
    "logPath": "",
    "p2pConfig": {
        "enable": false,
        "address": "localhost:64210"
    }
})delimiter";
    std::string image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        }
    ]
})delimiter";

    virtual void SetUp() override {
        system(("mkdir -p " + test_dir).c_str());

        system(("echo \'" + global_config_content + "\' > " + global_config_path).c_str());
        LOG_INFO("Global config file: ");
        system(("cat " + global_config_path).c_str());

        system(("echo \'" + image_config_content + "\' > " + image_config_path).c_str());
        LOG_INFO("Image config file: ");
        system(("cat " + image_config_path).c_str());

        imgservice = create_image_service(global_config_path.c_str());
        if(imgservice == nullptr) {
            LOG_ERROR("failed to create image service");
            exit(-1);
        }
    }
    virtual void TearDown() override {
        delete imgservice;
        system(("rm -rf " + test_dir).c_str());
    }
};

TEST_F(DevIDRegisterTest, register_dev_id) {
    ImageFile* imagefile0 = imgservice->create_image_file(image_config_path.c_str(), "");
    ImageFile* imagefile1 = imgservice->create_image_file(image_config_path.c_str(), "111");
    ImageFile* imagefile2 = imgservice->create_image_file(image_config_path.c_str(), "222");
    ImageFile* imagefile3 = imgservice->create_image_file(image_config_path.c_str(), "333");

    EXPECT_NE(imagefile0, nullptr);
    EXPECT_NE(imagefile1, nullptr);
    EXPECT_NE(imagefile2, nullptr);
    EXPECT_NE(imagefile3, nullptr);

    EXPECT_EQ(imgservice->find_image_file(""), nullptr);
    EXPECT_EQ(imgservice->find_image_file("111"), imagefile1);
    EXPECT_EQ(imgservice->find_image_file("222"), imagefile2);
    EXPECT_EQ(imgservice->find_image_file("333"), imagefile3);

    delete imagefile2;

    EXPECT_EQ(imgservice->find_image_file(""), nullptr);
    EXPECT_EQ(imgservice->find_image_file("111"), imagefile1);
    EXPECT_EQ(imgservice->find_image_file("222"), nullptr);
    EXPECT_EQ(imgservice->find_image_file("333"), imagefile3);

    ImageFile* dup = imgservice->create_image_file(image_config_path.c_str(), "111");

    EXPECT_EQ(dup, nullptr);
    EXPECT_EQ(imgservice->find_image_file("111"), imagefile1);

    delete imagefile0;
    delete imagefile1;
    delete imagefile3;
}

class HTTPServerTest : public DevIDRegisterTest {
public:
    virtual void SetUp() override {
        global_config_content = R"delimiter({
    "enableAudit": false,
    "logLevel": 1,
    "logPath": "",
    "p2pConfig": {
        "enable": false,
        "address": "localhost:64210"
    },
    "serviceConfig": {
        "enable": true
    }
})delimiter";

        DevIDRegisterTest::SetUp();
    }
    int request_snapshot(const char* request_url) {
        // auto request = new photon::net::cURL();
        // DEFER({ delete request; });

        // LOG_INFO("request url: `", request_url);
        // photon::net::StringWriter writer;
        // auto ret = request->POST(request_url, &writer, (int64_t)1000000);
        // LOG_INFO("response: `", writer.string);
        // return ret;

        auto client = photon::net::http::new_http_client();
        DEFER(delete client);
        auto op = client->new_operation(photon::net::http::Verb::GET, request_url);
        DEFER(client->destroy_operation(op));
        op->req.headers.content_length(0);
        // std::cout << "op->req.target(): " << op->req.target() << " op->req.query(): " << op->req.query() << std::endl;
        client->call(op);
        auto code = op->status_code;
        std::string buf;
        buf.resize(op->resp.headers.content_length());
        op->resp.read((void*)buf.data(), op->resp.headers.content_length());
        LOG_INFO(VALUE(buf));

        return code;
    }
};

TEST_F(HTTPServerTest, http_server) {
    ImageFile* imgfile = imgservice->create_image_file(image_config_path.c_str(), "123");
    EXPECT_NE(imgfile, nullptr);

    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot"), 400);
    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot?V#RNWQC&*@#"), 400);
    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot?dev_id=&config=/tmp/overlaybd/config.json"), 400);
    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot?dev_id=456&config=/tmp/overlaybd/config.json"), 404);
    EXPECT_EQ(request_snapshot("http://localhost:9862/snapshot?dev_id=123&config=/tmp/overlaybd/config.json"), 500);

    delete imgfile;
}

#define PREADV_SINGLE(file, buf, count, offset) ({ \
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = count }; \
    (file)->preadv(&iov, 1, offset); \
})

#define PWRITEV_SINGLE(file, buf, count, offset) ({ \
    struct iovec iov = { .iov_base = (void *)buf, .iov_len = count }; \
    (file)->pwritev(&iov, 1, offset); \
})

class CreateSnapshotTest : public DevIDRegisterTest {
public:
    const std::string new_image_config_path = test_dir + "/new_image_config.json";
    std::string new_image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        },
        {
            "file" : "/tmp/overlaybd/data0.lsmt"
        }
    ],
    "upper": {
        "index": "/tmp/overlaybd/index1.lsmt",
        "data": "/tmp/overlaybd/data1.lsmt"
    }
})delimiter";
    virtual void SetUp() override {
        image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        }
    ],
    "upper": {
        "index": "/tmp/overlaybd/index0.lsmt",
        "data": "/tmp/overlaybd/data0.lsmt"
    }
})delimiter";

        DevIDRegisterTest::SetUp();

        system(("echo \'" + new_image_config_content + "\' > " + new_image_config_path).c_str());
        LOG_INFO("New image config file: ");
        system(("cat " + new_image_config_path).c_str());

        srand(154574045);
    }

    void create_file_rw(const char *data_name, const char *index_name, bool sparse = false) {
        auto fdata = photon::fs::open_localfile_adaptor(data_name, O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        auto findex = photon::fs::open_localfile_adaptor(index_name, O_RDWR | O_CREAT | O_TRUNC, S_IRWXU);
        LSMT::LayerInfo args(fdata, findex);
        args.rw_type = sparse ? LSMT::RWType::Sparse : LSMT::RWType::Append;
        args.virtual_size = 64 << 20;
        auto file = LSMT::create_file_rw(args, true);
        delete file;
    }

    static off_t file_size(const std::string &path) {
        struct stat st;
        return ::stat(path.c_str(), &st) == 0 ? st.st_size : -1;
    }

    static void write_file(const std::string &path, const std::string &content) {
        int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        ASSERT_GE(fd, 0) << path;
        EXPECT_EQ(::write(fd, content.data(), content.size()), (ssize_t)content.size());
        ::close(fd);
    }

    static void append_bytes(const std::string &path, size_t count) {
        int fd = ::open(path.c_str(), O_WRONLY | O_APPEND);
        ASSERT_GE(fd, 0) << path;
        std::string junk(count, 'x');
        EXPECT_EQ(::write(fd, junk.data(), count), (ssize_t)count);
        ::close(fd);
    }

    std::string move_record(const std::string &data_path, const std::string &move_to) {
        return data_path + "\n" + move_to + "\n";
    }
};

TEST_F(CreateSnapshotTest, create_snapshot) {
    // imagefile0->pwrite( buf, 0, 1MB)
    // imagefile0->restack(xxx) //s config.v1.json.new
    // imagefile1->pread(buf1, 0, 1MB) imagefile0->pread(buf0...)
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    
    ImageFile* imgfile0 = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile0, nullptr);

    auto len = 1 << 20;
    ssize_t ret;
    ALIGNED_MEM4K(buf, len);
    ALIGNED_MEM4K(buf0, len);
    ALIGNED_MEM4K(buf1, len);

    for (auto i = 0; i < len; i++) {
        auto j = rand() % 256;
        buf[i] = j;
    }
    ret = PWRITEV_SINGLE(imgfile0, buf, len, 0);
    EXPECT_EQ(ret, len);

    EXPECT_EQ(imgfile0->create_snapshot(new_image_config_path.c_str()), 0);

    ImageFile* imgfile1 = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile1, nullptr);

    std::cout << "create_snapshot & verify" << std::endl;
    ret = PREADV_SINGLE(imgfile0, buf0, len, 0);
    EXPECT_EQ(ret, len);
    ret = PREADV_SINGLE(imgfile1, buf1, len, 0);
    EXPECT_EQ(ret, len);
    for(auto i = 0; i < len; i++) {
        EXPECT_EQ(buf0[i], buf1[i]);
        EXPECT_EQ(buf0[i], buf[i]);
    }

    for (auto i = 0; i < len / 2; i++) {
        auto j = rand() % 256;
        buf[i] = j;
    }
    ret = PWRITEV_SINGLE(imgfile0, buf, len / 2, len / 4);
    EXPECT_EQ(ret, len / 2);
    ret = PWRITEV_SINGLE(imgfile1, buf, len / 2, len / 4);
    EXPECT_EQ(ret, len / 2);

    std::cout << "verify file after pwrite" << std::endl;
    ret = PREADV_SINGLE(imgfile0, buf0, len, 0);
    EXPECT_EQ(ret, len);
    ret = PREADV_SINGLE(imgfile1, buf1, len, 0);
    EXPECT_EQ(ret, len);
    for(auto i = 0; i < len; i++) {
        EXPECT_EQ(buf0[i], buf1[i]);
        if(i >= len / 4 && i < len / 2 + len / 4)
            EXPECT_EQ(buf0[i], buf[i - len / 4]);
    }

    delete imgfile0;
    delete imgfile1;
}

TEST_F(CreateSnapshotTest, create_snapshot_sparse) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt", true);
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt", true);
    
    ImageFile* imgfile0 = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile0, nullptr);

    auto len = 1 << 20;
    ssize_t ret;
    ALIGNED_MEM4K(buf, len);
    ALIGNED_MEM4K(buf0, len);
    ALIGNED_MEM4K(buf1, len);

    for (auto i = 0; i < len; i++) {
        auto j = rand() % 256;
        buf[i] = j;
    }
    ret = PWRITEV_SINGLE(imgfile0, buf, len, 0);
    EXPECT_EQ(ret, len);

    EXPECT_EQ(imgfile0->create_snapshot(new_image_config_path.c_str()), 0);

    ImageFile* imgfile1 = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile1, nullptr);

    std::cout << "create_snapshot & verify" << std::endl;
    ret = PREADV_SINGLE(imgfile0, buf0, len, 0);
    EXPECT_EQ(ret, len);
    ret = PREADV_SINGLE(imgfile1, buf1, len, 0);
    EXPECT_EQ(ret, len);
    for(auto i = 0; i < len; i++) {
        EXPECT_EQ(buf0[i], buf1[i]);
        EXPECT_EQ(buf0[i], buf[i]);
    }

    for (auto i = 0; i < len / 2; i++) {
        auto j = rand() % 256;
        buf[i] = j;
    }
    ret = PWRITEV_SINGLE(imgfile0, buf, len / 2, len / 4);
    EXPECT_EQ(ret, len / 2);
    ret = PWRITEV_SINGLE(imgfile1, buf, len / 2, len / 4);
    EXPECT_EQ(ret, len / 2);

    std::cout << "verify file after pwrite" << std::endl;
    ret = PREADV_SINGLE(imgfile0, buf0, len, 0);
    EXPECT_EQ(ret, len);
    ret = PREADV_SINGLE(imgfile1, buf1, len, 0);
    EXPECT_EQ(ret, len);
    for(auto i = 0; i < len; i++) {
        EXPECT_EQ(buf0[i], buf1[i]);
        if(i >= len / 4 && i < len / 2 + len / 4)
            EXPECT_EQ(buf0[i], buf[i - len / 4]);
    }

    delete imgfile0;
    delete imgfile1;
}

TEST_F(CreateSnapshotTest, create_snapshot_failed) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    ImageFile* imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    std::cout << "set wrong new upper layer in config file" << std::endl;
    new_image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        },
        {
            "file" : "/tmp/overlaybd/data0.lsmt"
        }
    ],
    "upper": {
        "index": "/tmp/overlaybd/index1.lsmt",
        "data": "/tmp/overlaybd/data0.lsmt"
    }
})delimiter";
    system(("echo \'" + new_image_config_content + "\' > " + new_image_config_path).c_str());
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    delete imgfile;

    std::cout << "create snapshot for imgfile with only RO layers" << std::endl;
    image_config_content = R"delimiter({
    "lowers" : [
        {
            "file" : "/opt/overlaybd/baselayers/ext4_64"
        }
    ]
})delimiter";
    system(("echo \'" + image_config_content + "\' > " + image_config_path).c_str());
    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    delete imgfile;
}

namespace {
std::string upper_test_directory() {
    const char *base = getenv("OBD_TEST_TMPDIR");
    std::string path = std::string(base ? base : "/tmp") + "/upper-engine-XXXXXX";
    std::vector<char> name(path.begin(), path.end());
    name.push_back(0);
    auto result = mkdtemp(name.data());
    return result ? result : "";
}

int upper_fd_flags(const std::string &path) {
    auto directory = opendir("/proc/self/fd");
    if (!directory) return -1;
    DEFER(closedir(directory));
    while (auto entry = readdir(directory)) {
        char *end;
        int fd = strtol(entry->d_name, &end, 10);
        if (*end || end == entry->d_name) continue;
        char name[PATH_MAX];
        auto link = std::string("/proc/self/fd/") + entry->d_name;
        auto length = readlink(link.c_str(), name, sizeof(name) - 1);
        if (length < 0) continue;
        name[length] = 0;
        if (path == name) return fcntl(fd, F_GETFL);
    }
    return -1;
}

void check_upper_engine(uint32_t engine, bool sparse, bool snapshot = false) {
    std::thread worker([=] {
        auto directory = upper_test_directory();
        ASSERT_FALSE(directory.empty());
        auto data = directory + "/data";
        auto index = directory + "/index";
        auto lower_data = directory + "/lower-data";
        auto lower_index = directory + "/lower-index";
        auto lower = directory + "/lower";
        auto service_path = directory + "/service.json";
        auto image_path = directory + "/image.json";
        {
            std::ofstream service(service_path);
            service << "{\"ioEngine\":" << engine
                    << ",\"enableAudit\":false,\"logPath\":\"\",\"logLevel\":2,"
                    << "\"cacheConfig\":{\"cacheType\":\"file\",\"cacheDir\":\""
                    << directory << "/cache\"},\"gzipCacheConfig\":{\"enable\":false}}";
            std::ofstream image(image_path);
            image << "{\"lowers\":[{\"file\":\"" << lower
                  << "\"}],\"upper\":{\"data\":\"" << data
                  << "\",\"index\":\"" << index << "\"}}";
        }
        bool use_iouring = ImageConfigNS::is_iouring_ioengine(engine);
        ASSERT_EQ(photon::init(use_iouring ? photon::INIT_EVENT_IOURING
                                           : photon::INIT_EVENT_EPOLL,
                               photon::INIT_IO_LIBCURL | photon::INIT_IO_LIBAIO), 0);
        DEFER(photon::fini());
        {
            std::unique_ptr<IFile> fdata(open_localfile_adaptor(data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(open_localfile_adaptor(index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            info.rw_type = sparse ? LSMT::RWType::Sparse : LSMT::RWType::Hybrid;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
        }
        auto snapshot_path = directory + "/snapshot.json";
        if (snapshot) {
            auto snapshot_data = directory + "/snapshot-data";
            auto snapshot_index = directory + "/snapshot-index";
            std::unique_ptr<IFile> fdata(open_localfile_adaptor(
                snapshot_data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(open_localfile_adaptor(
                snapshot_index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            info.rw_type = sparse ? LSMT::RWType::Sparse : LSMT::RWType::Hybrid;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
            std::ofstream config(snapshot_path);
            config << "{\"lowers\":[{\"file\":\"" << lower
                   << "\"},{\"file\":\"" << data
                   << "\"}],\"upper\":{\"data\":\"" << snapshot_data
                   << "\",\"index\":\"" << snapshot_index << "\"}}";
        }
        std::vector<char> lower_input(4097, 'L');
        {
            std::unique_ptr<IFile> fdata(open_localfile_adaptor(
                lower_data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(open_localfile_adaptor(
                lower_index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
            iovec lower_iov{lower_input.data() + 1, 4096};
            ASSERT_EQ(layer->pwritev(&lower_iov, 1, 32768), 4096);
            std::unique_ptr<IFile> sealed(open_localfile_adaptor(
                lower.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(sealed, nullptr);
            ASSERT_EQ(layer->commit(LSMT::CommitArgs(sealed.get())), 0);
        }
        std::unique_ptr<ImageService> service(create_image_service(service_path.c_str()));
        ASSERT_NE(service, nullptr);
        std::unique_ptr<ImageFile> image(service->create_image_file(image_path.c_str(), ""));
        ASSERT_NE(image, nullptr);
        auto data_flags = upper_fd_flags(data);
        auto index_flags = upper_fd_flags(index);
        auto lower_flags = upper_fd_flags(lower);
        ASSERT_GE(data_flags, 0);
        ASSERT_GE(index_flags, 0);
        ASSERT_GE(lower_flags, 0);
        bool direct = engine == ioengine_libaio ||
                      engine == ImageConfigNS::IOENGINE_IOURING_DIRECT;
        EXPECT_EQ(bool(data_flags & O_DIRECT), direct);
        EXPECT_EQ(index_flags & O_DIRECT, 0);
        EXPECT_EQ(bool(lower_flags & O_DIRECT), direct);
        std::vector<char> input(8193, 'A'), output(8193, 0);
        iovec lower_read_iov{output.data() + 1, 4096};
        ASSERT_EQ(image->preadv(&lower_read_iov, 1, 32768), 4096);
        EXPECT_EQ(memcmp(lower_input.data() + 1, output.data() + 1, 4096), 0);
        iovec iov{input.data() + 1, 4096};
        iovec read_iov{output.data() + 1, 4096};
        ASSERT_EQ(image->pwritev(&iov, 1, 0), 4096);
        ASSERT_EQ(image->preadv(&read_iov, 1, 0), 4096);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 4096), 0);
        iov.iov_len = read_iov.iov_len = 4096;
        ASSERT_EQ(image->pwritev(&iov, 1, 0), 4096);
        ASSERT_EQ(image->preadv(&read_iov, 1, 0), 4096);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 4096), 0);
        iovec split[2]{{input.data() + 1, 4096}, {input.data() + 4097, 4096}};
        ASSERT_EQ(image->pwritev(split, 2, 4096), 8192);
        iovec read_split[2]{{output.data() + 1, 4096}, {output.data() + 4097, 4096}};
        ASSERT_EQ(image->preadv(read_split, 2, 4096), 8192);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 8192), 0);
        iov.iov_len = 4096;
        ASSERT_EQ(image->pwritev(&iov, 1, (1 << 20) - 4096), 4096);
        read_iov.iov_len = 4096;
        ASSERT_EQ(image->preadv(&read_iov, 1, (1 << 20) - 4096), 4096);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 4096), 0);
        std::vector<photon::join_handle *> writers;
        std::atomic<int> failures{0};
        size_t concurrent_size = 4096;
        for (int slot = 0; slot < 8; ++slot) {
            auto thread = photon::thread_create11([&, slot] {
                std::vector<char> buffer(concurrent_size + 1, 'a' + slot);
                iovec part{buffer.data() + 1, concurrent_size};
                auto offset = 65536 + slot * concurrent_size;
                for (int n = 0; n < 32; ++n)
                    if (image->pwritev(&part, 1, offset) != (ssize_t)concurrent_size)
                        ++failures;
            });
            writers.push_back(photon::thread_enable_join(thread));
        }
        for (auto thread : writers) photon::thread_join(thread);
        ASSERT_EQ(failures.load(), 0);
        if (snapshot)
            ASSERT_EQ(image->create_snapshot(snapshot_path.c_str()), 0);
        read_iov.iov_len = 4096;
        if (direct) {
            for (int slot = 0; slot < 8; ++slot) {
                ASSERT_EQ(image->preadv(&read_iov, 1, 65536 + slot * 4096), 4096);
                for (int byte = 0; byte < 4096; ++byte)
                    ASSERT_EQ(output[1 + byte], 'a' + slot);
            }
        } else {
            for (int slot = 0; slot < 8; ++slot) {
                ASSERT_EQ(image->preadv(&read_iov, 1, 65536 + slot * 4096), 4096);
                for (int byte = 0; byte < 4096; ++byte)
                    ASSERT_EQ(output[1 + byte], 'a' + slot);
            }
        }
        writers.clear();
        for (int writer = 0; writer < 2; ++writer) {
            auto thread = photon::thread_create11([&, writer] {
                std::vector<char> buffer(4097, writer ? 'D' : 'C');
                size_t size = 4096;
                iovec part{buffer.data() + 1, size};
                auto offset = direct ? 131072 + writer * 4096
                                     : (writer ? 32768 : 16384);
                for (int n = 0; n < 32; ++n)
                    if (image->pwritev(&part, 1, offset) != (ssize_t)part.iov_len)
                        ++failures;
            });
            writers.push_back(photon::thread_enable_join(thread));
        }
        for (auto thread : writers) photon::thread_join(thread);
        ASSERT_EQ(failures.load(), 0);
        for (int writer = 0; writer < 2; ++writer) {
            size_t size = 4096;
            auto offset = direct ? 131072 + writer * 4096
                                 : (writer ? 32768 : 16384);
            read_iov.iov_len = size;
            ASSERT_EQ(image->preadv(&read_iov, 1, offset), (ssize_t)size);
            for (size_t byte = 0; byte < size; ++byte)
                ASSERT_EQ(output[byte + 1], writer ? 'D' : 'C');
        }
        read_iov.iov_len = 4096;
        ASSERT_EQ(image->fdatasync(), 0);
        image.reset();
        image.reset(service->create_image_file(image_path.c_str(), ""));
        ASSERT_NE(image, nullptr);
        if (direct) {
            for (int slot = 0; slot < 8; ++slot) {
                ASSERT_EQ(image->preadv(&read_iov, 1, 65536 + slot * 4096), 4096);
                for (int byte = 0; byte < 4096; ++byte)
                    ASSERT_EQ(output[1 + byte], 'a' + slot);
            }
        } else {
            for (int slot = 0; slot < 8; ++slot) {
                ASSERT_EQ(image->preadv(&read_iov, 1, 65536 + slot * 4096), 4096);
                for (int byte = 0; byte < 4096; ++byte)
                    ASSERT_EQ(output[1 + byte], 'a' + slot);
            }
        }
        read_iov.iov_len = 4096;
        ASSERT_EQ(image->preadv(&read_iov, 1, (1 << 20) - 4096), 4096);
        EXPECT_EQ(memcmp(input.data() + 1, output.data() + 1, 4096), 0);
    });
    worker.join();
}
}

TEST(UpperIOEngine, HybridPsync) { check_upper_engine(ioengine_psync, false); }
TEST(UpperIOEngine, SparsePsync) { check_upper_engine(ioengine_psync, true); }
TEST(UpperIOEngine, HybridLibaio) { check_upper_engine(ioengine_libaio, false); }
TEST(UpperIOEngine, SparseLibaio) { check_upper_engine(ioengine_libaio, true); }
TEST(UpperIOEngine, HybridSnapshotLibaio) {
    check_upper_engine(ioengine_libaio, false, true);
}
TEST(UpperIOEngine, SparseSnapshotLibaio) {
    check_upper_engine(ioengine_libaio, true, true);
}
TEST(UpperIOEngine, HybridIouring) {
    check_upper_engine(ImageConfigNS::IOENGINE_IOURING, false);
}
TEST(UpperIOEngine, SparseIouring) {
    check_upper_engine(ImageConfigNS::IOENGINE_IOURING, true);
}
TEST(UpperIOEngine, HybridIouringDirect) {
    check_upper_engine(ImageConfigNS::IOENGINE_IOURING_DIRECT, false);
}
TEST(UpperIOEngine, SparseIouringDirect) {
    check_upper_engine(ImageConfigNS::IOENGINE_IOURING_DIRECT, true);
}

namespace {
// Writes a range whose length follows the device block size, reopens the image,
// and checks what the untouched part of the same host-fs block reads back as.
void check_sparse_reload(bool block4k) {
    std::thread worker([=] {
        ASSERT_EQ(photon::init(photon::INIT_EVENT_EPOLL,
                               photon::INIT_IO_LIBCURL | photon::INIT_IO_LIBAIO),
                  0);
        DEFER(photon::fini());

        auto directory = upper_test_directory();
        ASSERT_FALSE(directory.empty());
        auto data = directory + "/data";
        auto index = directory + "/index";
        auto lower_data = directory + "/lower-data";
        auto lower_index = directory + "/lower-index";
        auto lower = directory + "/lower";
        auto service_path = directory + "/service.json";
        auto image_path = directory + "/image.json";
        const size_t BLOCK = 4096;
        const char LOWER_FILL = (char)0xa5;

        {
            std::ofstream service(service_path);
            service << "{\"ioEngine\":" << ioengine_psync
                    << ",\"enableAudit\":false,\"logPath\":\"\",\"logLevel\":2,"
                    << "\"cacheConfig\":{\"cacheType\":\"file\",\"cacheDir\":\""
                    << directory << "/cache\"},\"gzipCacheConfig\":{\"enable\":false}}";
        }
        {
            std::unique_ptr<IFile> fdata(
                open_localfile_adaptor(data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(
                open_localfile_adaptor(index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            info.rw_type = LSMT::RWType::Sparse;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
        }
        {
            std::unique_ptr<IFile> fdata(open_localfile_adaptor(
                lower_data.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            std::unique_ptr<IFile> findex(open_localfile_adaptor(
                lower_index.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(fdata, nullptr);
            ASSERT_NE(findex, nullptr);
            LSMT::LayerInfo info(fdata.get(), findex.get());
            info.virtual_size = 1 << 20;
            std::unique_ptr<LSMT::IFileRW> layer(LSMT::create_file_rw(info, false));
            ASSERT_NE(layer, nullptr);
            std::vector<char> fill(BLOCK * 2, LOWER_FILL);
            ASSERT_EQ(layer->pwrite(fill.data(), fill.size(), 0), (ssize_t)fill.size());
            std::unique_ptr<IFile> sealed(
                open_localfile_adaptor(lower.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600));
            ASSERT_NE(sealed, nullptr);
            ASSERT_EQ(layer->commit(LSMT::CommitArgs(sealed.get())), 0);
        }
        {
            std::ofstream image(image_path);
            image << "{\"lowers\":[{\"file\":\"" << lower
                  << "\"}],\"upper\":{\"data\":\"" << data
                  << "\",\"index\":\"" << index << "\"},\"block4k\":"
                  << (block4k ? "true" : "false") << "}";
        }

        std::unique_ptr<ImageService> service(create_image_service(service_path.c_str()));
        ASSERT_NE(service, nullptr);
        std::unique_ptr<ImageFile> image(service->create_image_file(image_path.c_str(), ""));
        ASSERT_NE(image, nullptr);
        ASSERT_EQ(image->block_size, block4k ? 4096u : 512u);

        const size_t write_len = block4k ? BLOCK : 512;
        std::vector<char> write_buf(write_len, 'A');
        ASSERT_EQ(image->pwrite(write_buf.data(), write_len, BLOCK), (ssize_t)write_len);

        image.reset();
        image.reset(service->create_image_file(image_path.c_str(), ""));
        ASSERT_NE(image, nullptr);
        ASSERT_EQ(image->block_size, block4k ? 4096u : 512u);

        struct statfs host;
        ASSERT_EQ(0, statfs(directory.c_str(), &host));
        size_t host_block = host.f_bsize;
        ASSERT_LE(host_block, BLOCK);

        std::vector<char> read_buf(BLOCK, 0);
        ASSERT_EQ(image->pread(read_buf.data(), BLOCK, BLOCK), (ssize_t)BLOCK);
        for (size_t i = 0; i < write_len; i++)
            ASSERT_EQ(read_buf[i], 'A');
        if (block4k) {
            for (size_t i = write_len; i < BLOCK; i++)
                ASSERT_EQ(read_buf[i], LOWER_FILL);
        } else {
            size_t zero_end = std::min(BLOCK, (write_len + host_block - 1) / host_block * host_block);
            for (size_t i = write_len; i < zero_end; i++)
                ASSERT_EQ(read_buf[i], 0);
            for (size_t i = zero_end; i < BLOCK; i++)
                ASSERT_EQ(read_buf[i], LOWER_FILL);
        }

        std::vector<char> lower_buf(BLOCK, 0);
        ASSERT_EQ(image->pread(lower_buf.data(), BLOCK, 0), (ssize_t)BLOCK);
        for (size_t i = 0; i < BLOCK; i++)
            ASSERT_EQ(lower_buf[i], LOWER_FILL);
    });
    worker.join();
}
}  // namespace

TEST(DeviceBlock, SparseReloadSafeWith4K) {
    check_sparse_reload(true);
}

TEST(DeviceBlock, SparseReloadUnsafeWith512) {
    check_sparse_reload(false);
}

TEST_F(CreateSnapshotTest, create_snapshot_idempotent) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    auto sealed_size = file_size(data0);
    EXPECT_GT(sealed_size, (off_t)len);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_EQ(file_size(data0), sealed_size);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_invalid_lowers) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    auto size0 = file_size(data0);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/data1.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64", "digest": "sha256:0" },
        { "file" : "/tmp/overlaybd/data0.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    EXPECT_EQ(file_size(data0), size0);
    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_commit_failure) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    auto size0 = file_size(data0);

    // updating the config fails when its path is a directory
    ASSERT_EQ(::unlink(image_config_path.c_str()), 0);
    ASSERT_EQ(::mkdir(image_config_path.c_str(), 0755), 0);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    // the seal is not rolled back, its tail is unreachable for reads and writes
    EXPECT_GT(file_size(data0), size0);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf0, 4096, len), 4096);

    // the same request succeeds once the config path is writable again
    ASSERT_EQ(::rmdir(image_config_path.c_str()), 0);
    write_file(image_config_path, image_config_content);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_move_commit_failure) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string moved = "/tmp/overlaybd/archive/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    ::unlink(moved.c_str());

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/data0.lsmt" }
    ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);

    // updating the config fails when its path is a directory
    ASSERT_EQ(::unlink(image_config_path.c_str()), 0);
    ASSERT_EQ(::mkdir(image_config_path.c_str(), 0755), 0);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    // the move is undone, and neither the target nor the records are left behind
    EXPECT_EQ(::access(data0.c_str(), F_OK), 0);
    EXPECT_NE(::access(moved.c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);

    // the same request succeeds once the config path is writable again
    ASSERT_EQ(::rmdir(image_config_path.c_str()), 0);
    write_file(image_config_path, image_config_content);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_NE(::access(data0.c_str(), F_OK), 0);
    EXPECT_EQ(::access(moved.c_str(), F_OK), 0);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, reject_request_bad_lowers) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    // a request whose lowers is not an array is rejected instead of aborting the daemon
    write_file(new_image_config_path, R"delimiter({
    "lowers" : "invalid",
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : { "file" : "/opt/overlaybd/baselayers/ext4_64" },
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, "[1, 2]");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, reject_request_bad_fields) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    // a mistyped field would abort the accessor, so the request must be rejected first
    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/data0.lsmt", "size" : "0" }
    ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [ { "file" : 5 } ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" },
    "accelerationLayer" : "yes"
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_twice) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    create_file_rw("/tmp/overlaybd/data2.lsmt", "/tmp/overlaybd/index2.lsmt");

    auto len = 1 << 20;
    auto offset = 4 << 20;
    ALIGNED_MEM4K(buf0, len);
    ALIGNED_MEM4K(buf1, len);
    for (auto i = 0; i < len; i++) {
        buf0[i] = rand() % 256;
        buf1[i] = rand() % 256;
    }

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf0, len, 0), len);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf1, len, offset), len);

    auto config2 = test_dir + "/image_config2.json";
    write_file(config2, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/data0.lsmt" },
        { "file" : "/tmp/overlaybd/data1.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index2.lsmt", "data": "/tmp/overlaybd/data2.lsmt" }
})delimiter");
    EXPECT_EQ(imgfile->create_snapshot(config2.c_str()), 0);

    ALIGNED_MEM4K(buf, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf[i], buf0[i]);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf, len, offset), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf[i], buf1[i]);
    delete imgfile;

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf[i], buf0[i]);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf, len, offset), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf[i], buf1[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, recover_uncommitted_snapshot) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    auto orig_size = file_size(data0);
    delete imgfile;

    // a seal appended to the data file, then the process died
    append_bytes(data0, 4096);
    write_file(image_config_path + ".snapshot", "{}");

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    // the tail stays in place, a reopened layer never looks at it
    EXPECT_EQ(file_size(data0), orig_size + 4096);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, recover_committed_snapshot) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string moved = "/tmp/overlaybd/archive/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    ::unlink(moved.c_str());

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/data0.lsmt" }
    ],
    "upper": { "index" : "/tmp/overlaybd/index1.lsmt", "data" : "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    delete imgfile;

    // the snapshot committed and only the cleanup of the record was lost; the record
    // still names the previous upper, which the config no longer does
    write_file(image_config_path + ".snapshot.undo", move_record(data0, moved));

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);
    // the committed move is not undone
    EXPECT_NE(::access(data0.c_str(), F_OK), 0);
    EXPECT_EQ(::access(moved.c_str(), F_OK), 0);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_move) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string moved = "/tmp/overlaybd/archive/2026/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    ::unlink(moved.c_str());

    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/2026/data0.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    EXPECT_NE(::access(data0.c_str(), F_OK), 0);
    EXPECT_EQ(::access(moved.c_str(), F_OK), 0);

    // the same request describes the committed stack, so it is a no-op
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);
    delete imgfile;

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_move_target_exists) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    create_file_rw("/tmp/overlaybd/data2.lsmt", "/tmp/overlaybd/index2.lsmt");

    // the last lower names a file which is not the old upper, so it is a move
    // onto an occupied path
    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/data2.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_rejects_symlink_upper) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string link = "/tmp/overlaybd/data0_link.lsmt";
    const std::string moved = "/tmp/overlaybd/archive/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");
    ::unlink(link.c_str());
    ::unlink(moved.c_str());
    ASSERT_EQ(::symlink("data0.lsmt", link.c_str()), 0);

    // the device runs on a symlinked upper data file
    write_file(image_config_path, R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index": "/tmp/overlaybd/index0.lsmt", "data": "/tmp/overlaybd/data0_link.lsmt" }
})delimiter");
    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/data0.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);

    // a move would relocate the link itself and leave the new lower dangling
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_EQ(::access(link.c_str(), F_OK), 0);
    EXPECT_EQ(::access(data0.c_str(), F_OK), 0);
    EXPECT_NE(::access(moved.c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, create_snapshot_rejects_newline_target) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    // the last lower names a path holding a newline, which the undo record cannot store
    write_file(new_image_config_path, R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64" },
        { "file" : "/tmp/overlaybd/archive/data\n0.lsmt" }
    ],
    "upper": { "index": "/tmp/overlaybd/index1.lsmt", "data": "/tmp/overlaybd/data1.lsmt" }
})delimiter");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);

    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), -1);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, reject_layer_named_as_journal) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    // the upper data occupies a journal name and its content is not a snapshot record
    const std::string clash = image_config_path + ".snapshot";
    write_file(clash, "layer");

    std::string cfg = R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index": "/tmp/overlaybd/index0.lsmt", "data" : ")"delimiter";
    cfg += clash + R"delimiter(" }
})delimiter";
    write_file(image_config_path, cfg);

    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), ""), nullptr);
    // the recovery refuses instead of deleting a file which is not a snapshot record
    EXPECT_EQ(::access(clash.c_str(), F_OK), 0);
    ::unlink(clash.c_str());
}

TEST_F(CreateSnapshotTest, reject_symlinked_journal) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    // a layer which is a symlink to a journal file must not be deleted either
    const std::string clash = image_config_path + ".snapshot";
    const std::string link = "/tmp/overlaybd/data_link.lsmt";
    write_file(clash, "layer");
    ::unlink(link.c_str());
    ASSERT_EQ(::symlink(clash.c_str(), link.c_str()), 0);

    std::string cfg = R"delimiter({
    "lowers" : [ { "file" : "/opt/overlaybd/baselayers/ext4_64" } ],
    "upper": { "index": "/tmp/overlaybd/index0.lsmt", "data" : ")"delimiter";
    cfg += link + R"delimiter(" }
})delimiter";
    write_file(image_config_path, cfg);

    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), ""), nullptr);
    EXPECT_EQ(::access(clash.c_str(), F_OK), 0);
    EXPECT_EQ(::access(link.c_str(), F_OK), 0);
    ::unlink(link.c_str());
    ::unlink(clash.c_str());
}

TEST_F(CreateSnapshotTest, reject_dangling_journal) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    // a dangling symlink occupies the name and is not a record, so it stays
    const std::string clash = image_config_path + ".snapshot";
    ::unlink(clash.c_str());
    ASSERT_EQ(::symlink("/tmp/overlaybd/nowhere", clash.c_str()), 0);

    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), ""), nullptr);
    struct stat st;
    EXPECT_EQ(::lstat(clash.c_str(), &st), 0);
    ::unlink(clash.c_str());
}

TEST_F(CreateSnapshotTest, reject_request_named_as_journal) {
    create_file_rw("/tmp/overlaybd/data0.lsmt", "/tmp/overlaybd/index0.lsmt");
    create_file_rw("/tmp/overlaybd/data1.lsmt", "/tmp/overlaybd/index1.lsmt");

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);

    // the request sits on the pending record name, and the cleanup must not unlink it
    const std::string record = image_config_path + ".snapshot";
    write_file(record, new_image_config_content);
    EXPECT_EQ(imgfile->create_snapshot(record.c_str()), -1);
    EXPECT_EQ(::access(record.c_str(), F_OK), 0);

    // a symlink to the record is refused as well
    const std::string link = "/tmp/overlaybd/request_link.json";
    ::unlink(link.c_str());
    ASSERT_EQ(::symlink(record.c_str(), link.c_str()), 0);
    EXPECT_EQ(imgfile->create_snapshot(link.c_str()), -1);
    EXPECT_EQ(::access(record.c_str(), F_OK), 0);
    ::unlink(link.c_str());
    ::unlink(record.c_str());

    // the same request from its own path goes through
    write_file(new_image_config_path, new_image_config_content);
    EXPECT_EQ(imgfile->create_snapshot(new_image_config_path.c_str()), 0);

    delete imgfile;
}

TEST_F(CreateSnapshotTest, reject_lower_target_named_as_journal) {
    // a lower target file which occupies a journal name is refused as well
    const std::string clash = image_config_path + ".snapshot";
    write_file(clash, "layer");

    std::string cfg = R"delimiter({
    "lowers" : [
        { "file" : "/opt/overlaybd/baselayers/ext4_64", "targetFile" : ")"delimiter";
    cfg += clash + R"delimiter(" }
    ],
    "upper": { "index": "/tmp/overlaybd/index0.lsmt", "data" : "/tmp/overlaybd/data0.lsmt" }
})delimiter";
    write_file(image_config_path, cfg);

    EXPECT_EQ(imgservice->create_image_file(image_config_path.c_str(), ""), nullptr);
    EXPECT_EQ(::access(clash.c_str(), F_OK), 0);
    ::unlink(clash.c_str());
}

TEST_F(CreateSnapshotTest, recover_uncommitted_move) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    const std::string moved = data0 + ".moved";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt");

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    delete imgfile;

    // the layer was moved and sealed, then the process died before updating the config
    ::unlink(moved.c_str());
    ASSERT_EQ(::rename(data0.c_str(), moved.c_str()), 0);
    append_bytes(moved, 4096);
    write_file(image_config_path + ".snapshot", "{}");
    write_file(image_config_path + ".snapshot.undo", move_record(data0, moved));

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(::access(data0.c_str(), F_OK), 0);
    EXPECT_NE(::access(moved.c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot").c_str(), F_OK), 0);
    EXPECT_NE(::access((image_config_path + ".snapshot.undo").c_str(), F_OK), 0);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, recover_uncommitted_seal_of_sparse_upper) {
    const std::string data0 = "/tmp/overlaybd/data0.lsmt";
    create_file_rw(data0.c_str(), "/tmp/overlaybd/index0.lsmt", true);

    auto len = 1 << 20;
    ALIGNED_MEM4K(buf, len);
    for (auto i = 0; i < len; i++)
        buf[i] = rand() % 256;

    ImageFile *imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), len);
    auto sparse_size = file_size(data0);
    delete imgfile;

    // a seal which was never committed appended an index and a trailer
    append_bytes(data0, 4096);
    write_file(image_config_path + ".snapshot", "{}");
    ASSERT_GT(file_size(data0), sparse_size);

    imgfile = imgservice->create_image_file(image_config_path.c_str(), "");
    EXPECT_NE(imgfile, nullptr);
    // a sparse layer is cut back to its vsize when it is opened
    EXPECT_EQ(file_size(data0), sparse_size);

    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), len);
    for (auto i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;
}

TEST_F(CreateSnapshotTest, auto_create_upper_hybrid_and_reopen) {
    const std::string data_path = "/tmp/overlaybd/auto_hybrid_data.lsmt";
    const std::string index_path = "/tmp/overlaybd/auto_hybrid_index.lsmt";
    const std::string cfg_path = "/tmp/overlaybd/auto_hybrid_cfg.json";
    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());

    std::string cfg = R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" }
    ],
    "upper": {
        "data": "/tmp/overlaybd/auto_hybrid_data.lsmt",
        "index": "/tmp/overlaybd/auto_hybrid_index.lsmt",
        "createIfMissing": true,
        "vsize": 1,
        "rwType": "hybrid"
    }
})";
    write_file(cfg_path, cfg);

    ImageFile *imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    EXPECT_EQ(::access(data_path.c_str(), F_OK), 0);
    EXPECT_EQ(::access(index_path.c_str(), F_OK), 0);

    const size_t len = 64 * 1024;
    ALIGNED_MEM4K(buf, len);
    for (size_t i = 0; i < len; i++)
        buf[i] = static_cast<char>((i * 31 + 7) & 0xff);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), (ssize_t)len);
    delete imgfile;

    // Reopening with createIfMissing=true must preserve the existing upper data.
    imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), (ssize_t)len);
    for (size_t i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;

    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());
    ::unlink(cfg_path.c_str());
}

TEST_F(CreateSnapshotTest, auto_create_upper_validation_and_half_state) {
    const std::string data_path = "/tmp/overlaybd/auto_bad_data.lsmt";
    const std::string index_path = "/tmp/overlaybd/auto_bad_index.lsmt";
    const std::string cfg_path = "/tmp/overlaybd/auto_bad_cfg.json";
    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());

    // Missing vsize when createIfMissing=true must fail.
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "rwType": "hybrid"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);

    // Invalid rwType must fail.
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "vsize": 1,
        "rwType": "unknown"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);

    // Mistyped upper fields must be rejected cleanly without aborting the daemon.
    for (const char *bad_upper : {
             R"({"data":"/tmp/overlaybd/auto_bad_data.lsmt","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":"true","vsize":1})",
             R"({"data":"/tmp/overlaybd/auto_bad_data.lsmt","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":true,"vsize":-1})",
             R"({"data":"/tmp/overlaybd/auto_bad_data.lsmt","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":true,"vsize":"1"})",
             R"({"data":"/tmp/overlaybd/auto_bad_data.lsmt","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":true,"vsize":1,"rwType":1})"}) {
        std::string bad_cfg =
            std::string(R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":)") +
            bad_upper + "}";
        write_file(cfg_path, bad_cfg);
        EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
    }

    // vsize exceeding LSMT's 50-bit sector offset limit (512 PiB) must fail.
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "vsize": 536870912,
        "rwType": "hybrid"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);

    // Mistyped top-level / download / upper fields and empty paths with createIfMissing=true
    // must be rejected cleanly with EINVAL without aborting or silently falling back to RO.
    for (const char *bad_cfg_json : {
             R"([1, 2, 3])",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"resultFile":123})",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"recordTracePath":42})",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"download":{"enable":"yes"}})",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{"data":"","index":"/tmp/overlaybd/auto_bad_index.lsmt","createIfMissing":true,"vsize":1}})",
             R"({"lowers":[{"file":"/opt/overlaybd/baselayers/ext4_64"}],"upper":{"data":"/tmp/overlaybd/auto_bad_data.lsmt","createIfMissing":true,"vsize":1}})"}) {
        write_file(cfg_path, bad_cfg_json);
        EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
        EXPECT_EQ(errno, EINVAL);
    }

    // Half-present state (data exists, index absent) must fail with EEXIST without clobbering data,
    // preserve errno even when resultFile cannot be opened, and populate resultFile when writable.
    const std::string res_path = "/tmp/overlaybd/auto_bad_result.txt";
    ::unlink(res_path.c_str());
    write_file(data_path, "existing");
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "resultFile": "/tmp/overlaybd/nonexistent_dir/result.txt",
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "vsize": 1,
        "rwType": "hybrid"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
    EXPECT_EQ(errno, EEXIST);
    EXPECT_EQ(::access(data_path.c_str(), F_OK), 0);
    EXPECT_NE(::access(index_path.c_str(), F_OK), 0);

    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "resultFile": "/tmp/overlaybd/auto_bad_result.txt",
    "upper": {
        "data": "/tmp/overlaybd/auto_bad_data.lsmt",
        "index": "/tmp/overlaybd/auto_bad_index.lsmt",
        "createIfMissing": true,
        "vsize": 1,
        "rwType": "hybrid"
    }
})");
    EXPECT_EQ(imgservice->create_image_file(cfg_path.c_str(), ""), nullptr);
    EXPECT_EQ(errno, EEXIST);
    {
        std::ifstream rf(res_path);
        std::string res_content;
        std::getline(rf, res_content);
        EXPECT_NE(res_content.find("half-present"), std::string::npos) << res_content;
    }

    ::unlink(res_path.c_str());
    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());
    ::unlink(cfg_path.c_str());
}

TEST_F(CreateSnapshotTest, auto_create_upper_snapshot_guards) {
    const std::string data0 = "/tmp/overlaybd/snap_auto_data0.lsmt";
    const std::string index0 = "/tmp/overlaybd/snap_auto_index0.lsmt";
    const std::string data1 = "/tmp/overlaybd/snap_auto_data1.lsmt";
    const std::string index1 = "/tmp/overlaybd/snap_auto_index1.lsmt";
    const std::string cfg_path = "/tmp/overlaybd/snap_auto_cfg.json";
    const std::string new_cfg_path = "/tmp/overlaybd/snap_auto_new_cfg.json";
    const std::string dir_link = "/tmp/overlaybd/snap_auto_dir_link";
    for (const auto &p : {data0, index0, data1, index1, cfg_path, new_cfg_path,
                          cfg_path + ".snapshot", cfg_path + ".snapshot.undo", dir_link}) {
        ::unlink(p.c_str());
    }

    // Start from a 64 MiB sparse upper layer.
    create_file_rw(data0.c_str(), index0.c_str(), true);
    write_file(cfg_path, R"({
    "lowers": [{ "file": "/opt/overlaybd/baselayers/ext4_64" }],
    "upper": {
        "data": "/tmp/overlaybd/snap_auto_data0.lsmt",
        "index": "/tmp/overlaybd/snap_auto_index0.lsmt"
    }
})");
    ImageFile *imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);

    // 1. Snapshot switching sparse -> append must fail without creating files.
    write_file(new_cfg_path, R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/snap_auto_data0.lsmt" }
    ],
    "upper": {
        "data": "/tmp/overlaybd/snap_auto_data1.lsmt",
        "index": "/tmp/overlaybd/snap_auto_index1.lsmt",
        "createIfMissing": true,
        "rwType": "append"
    }
})");
    EXPECT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(data1.c_str(), F_OK), 0);
    EXPECT_NE(::access(index1.c_str(), F_OK), 0);

    // 2. Snapshot with mismatched vsize (1 GiB vs running 64 MiB) must fail without creating files.
    write_file(new_cfg_path, R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/snap_auto_data0.lsmt" }
    ],
    "upper": {
        "data": "/tmp/overlaybd/snap_auto_data1.lsmt",
        "index": "/tmp/overlaybd/snap_auto_index1.lsmt",
        "createIfMissing": true,
        "vsize": 1
    }
})");
    EXPECT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), -1);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_NE(::access(data1.c_str(), F_OK), 0);

    // 3. Reserved journal path collisions (direct and via symlinked parent dir) must fail.
    ASSERT_EQ(::symlink("/tmp/overlaybd", dir_link.c_str()), 0);
    for (const std::string &bad_data :
         {cfg_path + ".snapshot", cfg_path + ".snapshot.undo",
          dir_link + "/snap_auto_cfg.json.snapshot.undo"}) {
        std::string bad_snap = std::string(R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/snap_auto_data0.lsmt" }
    ],
    "upper": {
        "data": ")") + bad_data + R"(",
        "index": "/tmp/overlaybd/snap_auto_index1.lsmt",
        "createIfMissing": true
    }
})";
        write_file(new_cfg_path, bad_snap);
        EXPECT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), -1);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_NE(::access((cfg_path + ".snapshot").c_str(), F_OK), 0);
        EXPECT_NE(::access((cfg_path + ".snapshot.undo").c_str(), F_OK), 0);
        EXPECT_NE(::access(index1.c_str(), F_OK), 0);
    }

    // 4. Snapshot omitting rwType and vsize inherits sparse mode and exact 64 MiB size;
    //    subsequent writes survive reopen.
    write_file(new_cfg_path, R"({
    "lowers": [
        { "file": "/opt/overlaybd/baselayers/ext4_64" },
        { "file": "/tmp/overlaybd/snap_auto_data0.lsmt" }
    ],
    "upper": {
        "data": "/tmp/overlaybd/snap_auto_data1.lsmt",
        "index": "/tmp/overlaybd/snap_auto_index1.lsmt",
        "createIfMissing": true
    }
})");
    ASSERT_EQ(imgfile->create_snapshot(new_cfg_path.c_str()), 0);
    struct stat st = {};
    ASSERT_EQ(imgfile->fstat(&st), 0);
    EXPECT_EQ(st.st_size, 64 << 20);

    const size_t len = 64 * 1024;
    ALIGNED_MEM4K(buf, len);
    for (size_t i = 0; i < len; i++)
        buf[i] = static_cast<char>((i * 17 + 3) & 0xff);
    EXPECT_EQ(PWRITEV_SINGLE(imgfile, buf, len, 0), (ssize_t)len);
    delete imgfile;

    imgfile = imgservice->create_image_file(cfg_path.c_str(), "");
    ASSERT_NE(imgfile, nullptr);
    ALIGNED_MEM4K(buf0, len);
    EXPECT_EQ(PREADV_SINGLE(imgfile, buf0, len, 0), (ssize_t)len);
    for (size_t i = 0; i < len; i++)
        EXPECT_EQ(buf0[i], buf[i]);
    delete imgfile;

    for (const auto &p : {data0, index0, data1, index1, cfg_path, new_cfg_path,
                          cfg_path + ".snapshot", cfg_path + ".snapshot.undo", dir_link}) {
        ::unlink(p.c_str());
    }
}

namespace {
class FailCreateIOFile : public photon::fs::ForwardFile_Ownership {
public:
    bool fail_write = false;
    bool short_write = false;
    bool fail_truncate = false;

    explicit FailCreateIOFile(photon::fs::IFile *file)
        : photon::fs::ForwardFile_Ownership(file, true) {}

    ssize_t write(const void *buf, size_t count) override {
        if (fail_write) {
            errno = ENOSPC;
            return -1;
        }
        if (short_write) {
            return count > 1 ? static_cast<ssize_t>(count / 2) : 0;
        }
        return m_file->write(buf, count);
    }

    int ftruncate(off_t length) override {
        if (fail_truncate) {
            errno = EFBIG;
            return -1;
        }
        return m_file->ftruncate(length);
    }
};
} // namespace

TEST_F(CreateSnapshotTest, create_file_rw_propagates_io_errors) {
    const std::string data_path = "/tmp/overlaybd/fail_io_data.lsmt";
    const std::string index_path = "/tmp/overlaybd/fail_io_index.lsmt";
    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());

    // Header write failure on fdata returns nullptr and preserves ENOSPC.
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        FailCreateIOFile findex(photon::fs::open_localfile_adaptor(
            index_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        fdata.fail_write = true;
        LSMT::LayerInfo args(&fdata, &findex);
        args.virtual_size = 1 << 20;
        args.rw_type = LSMT::RWType::Hybrid;
        auto *created = LSMT::create_file_rw(args, false);
        int saved = errno;
        EXPECT_EQ(created, nullptr);
        EXPECT_EQ(saved, ENOSPC);
    }

    // Short header write must report EIO instead of stale errno (e.g. ENOENT).
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        FailCreateIOFile findex(photon::fs::open_localfile_adaptor(
            index_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        fdata.short_write = true;
        errno = ENOENT;
        LSMT::LayerInfo args(&fdata, &findex);
        args.virtual_size = 1 << 20;
        args.rw_type = LSMT::RWType::Hybrid;
        auto *created = LSMT::create_file_rw(args, false);
        int saved = errno;
        EXPECT_EQ(created, nullptr);
        EXPECT_EQ(saved, EIO);
    }

    // Header write failure on findex returns nullptr and preserves ENOSPC.
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        FailCreateIOFile findex(photon::fs::open_localfile_adaptor(
            index_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        findex.fail_write = true;
        LSMT::LayerInfo args(&fdata, &findex);
        args.virtual_size = 1 << 20;
        args.rw_type = LSMT::RWType::Hybrid;
        auto *created = LSMT::create_file_rw(args, false);
        int saved = errno;
        EXPECT_EQ(created, nullptr);
        EXPECT_EQ(saved, ENOSPC);
    }

    // ftruncate failure on sparse layer returns nullptr and preserves EFBIG.
    {
        FailCreateIOFile fdata(photon::fs::open_localfile_adaptor(
            data_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        FailCreateIOFile findex(photon::fs::open_localfile_adaptor(
            index_path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600));
        fdata.fail_truncate = true;
        LSMT::LayerInfo args(&fdata, &findex);
        args.virtual_size = 1 << 20;
        args.rw_type = LSMT::RWType::Sparse;
        auto *created = LSMT::create_file_rw(args, false);
        int saved = errno;
        EXPECT_EQ(created, nullptr);
        EXPECT_EQ(saved, EFBIG);
    }

    ::unlink(data_path.c_str());
    ::unlink(index_path.c_str());
}

int main(int argc, char** argv) {
    photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_DEFAULT);
    DEFER(photon::fini(););
    ::testing::InitGoogleTest(&argc, argv);
    auto ret = RUN_ALL_TESTS();
    return ret;
}
