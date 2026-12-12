#pragma once

#include <string>

namespace amidisk::compose {

int cmd_compose_plan(const std::string& descriptor);
int cmd_compose_ls(const std::string& descriptor, const std::string& partition);
int cmd_compose_build(const std::string& descriptor, const std::string& out, bool force,
                      bool check);
int cmd_compose_image(const std::string& descriptor, const std::string& cache_dir, bool quiet);
int cmd_compose_session(const std::string& descriptor);
int cmd_compose_writeback(const std::string& descriptor, const std::string& image, const std::string& key,
                          const std::string& cache_dir, bool dry_run);
int cmd_compose_flatten(const std::string& descriptor, const std::string& out,
                        const std::string& delta, const std::string& cache_dir);

}  // namespace amidisk::compose
