#pragma once

#include <string>

namespace amidisk::compose {

int cmd_compose_plan(const std::string& descriptor);
int cmd_compose_ls(const std::string& descriptor, const std::string& partition);
int cmd_compose_build(const std::string& descriptor, const std::string& out, bool force,
                      bool check);
int cmd_compose_image(const std::string& descriptor, const std::string& cache_dir, bool quiet);

}  // namespace amidisk::compose
