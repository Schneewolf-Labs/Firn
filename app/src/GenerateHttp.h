#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

// The plumbing the image model backends share: HTTP by shelling out to curl
// (PowerShell on Windows), with every payload and every secret passed through
// a file. A base64 image is far past any platform's command line limit, and a
// key on the command line can be read by anyone on the machine who lists the
// running processes.
namespace firn::genhttp::detail {

std::string run(const std::string& cmd, size_t cap = 64u << 20);
std::filesystem::path scratch_file(const char* suffix);
// Writes a file only its owner can read. False when it could not be made.
bool write_private(const std::filesystem::path& path, const std::string& content);

// `bearer`, when not empty, goes out as "Authorization: Bearer ..." by way of
// a private file that is removed again before this returns. An error reply's
// body is returned like any other, so the caller can say what went wrong.
std::string post_json(const std::string& url, const std::string& body, size_t cap = 64u << 20,
                      const std::string& bearer = {}, int timeout = 900);
std::string get(const std::string& url, size_t cap = 64u << 20, const std::string& bearer = {});

std::string base64(const std::vector<uint8_t>& d);
std::vector<uint8_t> unbase64(const std::string& s);

}  // namespace firn::genhttp::detail
