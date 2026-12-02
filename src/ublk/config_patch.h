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

#include <rapidjson/document.h>

#include <string>

// Rewrite every cache directory in a service config JSON to live under
// cache_dir (registry cache -> <cache_dir>/registry_cache, gzip cache ->
// <cache_dir>/gzip_cache). Returns 0 on success, -1 if doc is not an object.
// Kept apart from ublk_device.cpp so it is unit-testable without
// photon/ImageService.
int ublk_patch_cache_dirs(rapidjson::Document &doc, const std::string &cache_dir);

// Derive the per-image cache subdirectory name from the canonicalized
// (realpath'd) image config path: 16 hex chars of FNV-1a 64. Cache identity
// follows the image, so remounting the same image hits a warm cache while
// different images can never share a directory.
std::string ublk_image_cache_key(const std::string &canonical_path);

// Whether an image config (config.v1.json content) has a writable upper
// layer. Writable images must be mounted exclusively: concurrent mounts
// would corrupt the upper layer, so they are restricted to cache instance
// slot 0 (read-only images may claim further slots concurrently).
bool ublk_config_has_upper(const std::string &image_json);
