#pragma once

#include <filesystem>
#include <string>
#include <vector>

bool path_is_within(const std::filesystem::path &root,
                    const std::filesystem::path &p);

bool resolve_confined_path(const std::string &root, bool allow_outside_root,
                           const std::string &requested,
                           std::filesystem::path &out, std::string &err);

bool ensure_parent_dirs(const std::filesystem::path &parent,
                        std::vector<std::filesystem::path> &created,
                        std::string &err);

void remove_created_dirs(std::vector<std::filesystem::path> &created);

bool read_file_bytes(const std::filesystem::path &path, std::string &out,
                     std::string &err);

bool write_file_atomic(const std::filesystem::path &path,
                       const std::string &content, std::string &err);

bool write_file_append(const std::filesystem::path &path,
                       const std::string &content, std::string &err);

std::string system_error_message();
