#pragma once
// SPDX-License-Identifier: GPL-2.0-or-later
// Compiled GPU programs kept on disk between sessions. Some drivers compile every program again at every open:
// 15-24 s on an Intel HD 615 (measured 2026-12-23), longer than a client waits for its first picture.
//
// The folder is "cache" beside the kernels folder, so it is exactly as protected as the kernels themselves; where it
// cannot be written, nothing is cached. An entry is used only for the same source, options, device and driver, and
// anything wrong with it means compiling from source as before.
#include "opencl_runtime.h"
inline std::filesystem::path& programCacheDirectory() {
    static std::filesystem::path directory; // empty: no cache (component tests)
    return directory;
}
inline uint64_t cacheHash(const void* data, size_t size, uint64_t hash) {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < size; i++) hash = (hash ^ p[i]) * 1099511628211ull;
    return hash;
}
inline std::filesystem::path programCacheFile(OpenCL& cl, cl_device_id id, const std::vector<uint8_t>& source, const std::string& options) {
    if (programCacheDirectory().empty()) return {};
    const std::string text = options + '\n' + cl.info(id, CL_DEVICE_NAME) + '\n' + cl.info(id, CL_DEVICE_VERSION) + '\n' + cl.info(id, CL_DRIVER_VERSION);
    uint64_t a = cacheHash(source.data(), source.size(), 14695981039346656037ull), b = cacheHash(source.data(), source.size(), 0x9e3779b97f4a7c15ull);
    a = cacheHash(text.data(), text.size(), a); b = cacheHash(text.data(), text.size(), b);
    char name[48]; std::snprintf(name, sizeof(name), "%016llx%016llx.bin", (unsigned long long)a, (unsigned long long)b);
    return programCacheDirectory() / name;
}
// File: 8-byte checksum of the binary, then the binary.
inline cl_program loadCachedProgram(OpenCL& cl, cl_context context, cl_device_id id, const std::filesystem::path& path, const std::string& options) {
    std::error_code ignored;
    if (path.empty() || !std::filesystem::is_regular_file(path, ignored)) return nullptr;
    try {
        const std::vector<uint8_t> file = readFile(path);
        uint64_t sum = 0;
        if (file.size() <= sizeof(sum)) return nullptr;
        std::memcpy(&sum, file.data(), sizeof(sum));
        const unsigned char* binary = file.data() + sizeof(sum);
        const size_t size = file.size() - sizeof(sum);
        if (cacheHash(binary, size, 14695981039346656037ull) != sum) return nullptr;
        cl_int status = CL_SUCCESS, error = CL_SUCCESS;
        cl_program program = cl.clCreateProgramWithBinary(context, 1, &id, &size, &binary, &status, &error);
        if (error || !program) return nullptr;
        if (status || cl.clBuildProgram(program, 1, &id, options.c_str(), nullptr, nullptr)) { cl.clReleaseProgram(program); return nullptr; }
        return program;
    } catch (const std::exception&) { return nullptr; }
}
inline void saveCachedProgram(OpenCL& cl, cl_program program, const std::filesystem::path& path) {
    if (path.empty()) return;
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    size_t size = 0;
    if (cl.clGetProgramInfo(program, CL_PROGRAM_BINARY_SIZES, sizeof(size), &size, nullptr) || !size) return;
    std::vector<unsigned char> binary(size);
    unsigned char* pointer = binary.data();
    if (cl.clGetProgramInfo(program, CL_PROGRAM_BINARIES, sizeof(pointer), &pointer, nullptr)) return;
    const uint64_t sum = cacheHash(binary.data(), size, 14695981039346656037ull);
    // Written aside and renamed, so a half-written entry is never read under its real name.
    auto temporary = path; temporary += ".tmp";
    {
        std::ofstream file(temporary, std::ios::binary);
        if (!file.write(reinterpret_cast<const char*>(&sum), sizeof(sum)) || !file.write(reinterpret_cast<const char*>(binary.data()), std::streamsize(size))) return;
    }
    std::filesystem::rename(temporary, path, error);
    if (error) std::filesystem::remove(temporary, error);
}
