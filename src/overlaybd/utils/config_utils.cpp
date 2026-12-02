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

#include "config_utils.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <fstream>
#include <iterator>

#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace ConfigUtils {

// Returns the parent object of the last path segment, creating missing
// intermediate objects; null when the path or a parent is not an object.
static rapidjson::Value *parent_of(rapidjson::Document &doc, const char *key,
                                   std::string &leaf) {
    auto &alloc = doc.GetAllocator();
    std::string path(key);
    size_t begin = path.find_first_not_of('/');
    if (begin == std::string::npos)
        return nullptr;
    rapidjson::Value *cur = &doc;
    while (true) {
        size_t slash = path.find('/', begin);
        std::string name =
            path.substr(begin, slash == std::string::npos ? std::string::npos : slash - begin);
        if (slash == std::string::npos) {
            leaf = name;
            return cur;
        }
        if (!cur->IsObject())
            return nullptr;
        if (!cur->HasMember(name.c_str())) {
            rapidjson::Value key_val(name.c_str(), alloc);
            cur->AddMember(key_val, rapidjson::Value(rapidjson::kObjectType), alloc);
        }
        auto &child = (*cur)[name.c_str()];
        if (!child.IsObject())
            child.SetObject();
        cur = &child;
        begin = path.find_first_not_of('/', slash);
        if (begin == std::string::npos)
            return nullptr;
    }
}

// RemoveMember() drops only the first match, while a parsed document can
// contain duplicate keys.
static void remove_all(rapidjson::Value &obj, const char *name) {
    while (obj.RemoveMember(name)) {
    }
}

void apply_daemon_only(Document &doc, const DaemonOnly *items, size_t n) {
    auto &alloc = doc.GetAllocator();
    for (size_t i = 0; i < n; i++) {
        std::string leaf;
        auto *parent = parent_of(doc, items[i].key, leaf);
        if (!parent || !parent->IsObject())
            continue;
        remove_all(*parent, leaf.c_str());
        rapidjson::Value key_val(leaf.c_str(), alloc);
        rapidjson::Value value(false);
        parent->AddMember(key_val, value, alloc);
    }
}

void apply_workspace_paths(Document &doc, const WorkspacePath *items, size_t n,
                           const std::string &workspace) {
    auto &alloc = doc.GetAllocator();
    for (size_t i = 0; i < n; i++) {
        std::string leaf;
        auto *parent = parent_of(doc, items[i].key, leaf);
        if (!parent || !parent->IsObject())
            continue;
        std::string path = workspace + "/" + items[i].subdir;
        remove_all(*parent, leaf.c_str());
        rapidjson::Value key_val(leaf.c_str(), alloc);
        rapidjson::Value value(path.c_str(), alloc);
        parent->AddMember(key_val, value, alloc);
    }
}

int load_json(const std::string &path, Document &doc) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        fprintf(stderr, "cannot read config %s: %s\n", path.c_str(), strerror(errno));
        return -1;
    }
    std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    doc.Parse(json.c_str(), json.size());
    if (doc.HasParseError() || !doc.IsObject()) {
        fprintf(stderr, "invalid config %s\n", path.c_str());
        return -1;
    }
    return 0;
}

int write_json(Document &doc, const std::string &path) {
    rapidjson::StringBuffer sb;
    rapidjson::Writer<rapidjson::StringBuffer> writer(sb);
    doc.Accept(writer);

    std::ofstream out(path, std::ios::trunc);
    if (!out) {
        fprintf(stderr, "cannot write %s: %s\n", path.c_str(), strerror(errno));
        return -1;
    }
    out.write(sb.GetString(), sb.GetSize());
    out.close();
    if (!out) {
        fprintf(stderr, "cannot write %s: %s\n", path.c_str(), strerror(errno));
        return -1;
    }
    return 0;
}

} // namespace ConfigUtils