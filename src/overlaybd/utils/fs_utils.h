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

#include <sys/types.h>

#include <string>

// Creates `path` and its missing parents; an existing directory is accepted.
int mkdir_p(const std::string &path, mode_t mode);

// Removes `path` recursively; symlinks are removed, not followed.
int rm_rf(const std::string &path);

// Removes every entry inside the directory referred to by `dirfd`; symlinks
// are removed, not followed.
int rm_rf_contents(int dirfd);