// Utilization Observatory : real RTX 5090 / CUDA hardware proof primitives.
// Real allocation, real H2D/D2H, real kernels, real events/synchronization. Every CUDA
// call is checked; a time is negative when one of them failed.
// Copyright 2026 Summon Software Labs. Apache-2.0.
#include <cuda_runtime.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

__global__ void uo_scale_kernel(float* out, const float* in, long long n) {
    long long i = static_cast<long long>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) out[i] = in[i] * 2.0f;
}

static const char* last_err = nullptr;
static std::map<void*, size_t> held;   // device memory of the proof

static bool good(cudaError_t e) {
    if (e == cudaSuccess) return true;
    last_err = cudaGetErrorString(e);
    return false;
}

extern "C" int uo_cuda_device_count() {
    int n = 0;
    return good(cudaGetDeviceCount(&n)) ? n : 0;
}

extern "C" const char* uo_cuda_device_name(int index) {
    static char name[320];
    cudaDeviceProp prop;
    if (!good(cudaGetDeviceProperties(&prop, index))) return "unknown";
    std::snprintf(name, sizeof(name), "%s (sm_%d, %d SM, %.1f MiB)",
                  prop.name, prop.major * 10 + prop.minor, prop.multiProcessorCount,
                  static_cast<double>(prop.totalGlobalMem) / (1024.0 * 1024.0));
    return name;
}

extern "C" bool uo_cuda_alloc(void** ptr, size_t bytes) {
    *ptr = nullptr;
    if (!good(cudaMalloc(ptr, bytes))) return false;
    held[*ptr] = bytes;
    return true;
}
extern "C" bool uo_cuda_free(void* ptr) { return good(cudaFree(ptr)) && held.erase(ptr) == 1; }
extern "C" size_t uo_cuda_held_bytes() {
    size_t total = 0;
    for (const auto& h : held) total += h.second;
    return total;
}
extern "C" bool uo_cuda_sync() { return good(cudaDeviceSynchronize()); }
extern "C" const char* uo_cuda_last_error() { return last_err ? last_err : "none"; }

extern "C" bool uo_cuda_fill(void* ptr, int value, size_t bytes) { return good(cudaMemset(ptr, value, bytes)); }
extern "C" bool uo_cuda_holds(const void* ptr, int value, size_t bytes) {
    const size_t part = 16u << 20;
    std::vector<unsigned char> back(part);
    for (size_t at = 0; at < bytes; at += part) {
        const size_t len = bytes - at < part ? bytes - at : part;
        if (!good(cudaMemcpy(back.data(), static_cast<const char*>(ptr) + at, len, cudaMemcpyDeviceToHost))) return false;
        for (size_t i = 0; i < len; ++i) if (back[i] != static_cast<unsigned char>(value)) return false;
    }
    return true;
}

// The device time of `work`, in milliseconds.
template <typename Work>
static double timed(Work work) {
    cudaEvent_t e0 = nullptr, e1 = nullptr;
    float elapsed = -1.0f;
    const bool ok = good(cudaEventCreate(&e0)) && good(cudaEventCreate(&e1)) && good(cudaEventRecord(e0)) && work() &&
                    good(cudaEventRecord(e1)) && good(cudaEventSynchronize(e1)) && good(cudaEventElapsedTime(&elapsed, e0, e1));
    if (e0) cudaEventDestroy(e0);
    if (e1) cudaEventDestroy(e1);
    return ok ? static_cast<double>(elapsed) : -1.0;
}

// Runs kernels for `ms` milliseconds; each batch completes before the time is read, so
// that no work is left in the queue afterwards.
static bool run_kernels(int ms, float* d_out, const float* d_in, long long n) {
    const auto start = std::chrono::steady_clock::now();
    do {
        for (int i = 0; i < 16; ++i) uo_scale_kernel<<<static_cast<unsigned>((n + 255) / 256), 256>>>(d_out, d_in, n);
        if (!good(cudaGetLastError()) || !uo_cuda_sync()) return false;
    } while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(ms));
    return true;
}

extern "C" double uo_cuda_run_busy_ms(int ms) {
    const long long n = 4ll * 1024 * 1024;
    void *d_out = nullptr, *d_in = nullptr;
    double time = -1.0;
    if (uo_cuda_alloc(&d_out, n * sizeof(float)) && uo_cuda_alloc(&d_in, n * sizeof(float)) && uo_cuda_fill(d_in, 0, n * sizeof(float)))
        time = timed([&] { return run_kernels(ms, static_cast<float*>(d_out), static_cast<const float*>(d_in), n); });
    if (d_in && !uo_cuda_free(d_in)) time = -1.0;
    if (d_out && !uo_cuda_free(d_out)) time = -1.0;
    return time;
}

extern "C" double uo_cuda_measure_h2d(size_t bytes, void* device, const void* host) {
    return timed([&] { return good(cudaMemcpy(device, host, bytes, cudaMemcpyHostToDevice)); });
}
extern "C" double uo_cuda_measure_d2h(size_t bytes, void* host, const void* device) {
    return timed([&] { return good(cudaMemcpy(host, device, bytes, cudaMemcpyDeviceToHost)); });
}

extern "C" bool uo_cuda_parity(const float* buf, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        float expected = static_cast<float>(i % 1024) * 2.0f;
        if (buf[i] != expected) return false;
    }
    return true;
}

// Real useful-work path: allocate, H2D, run kernels, D2H, return elapsed (ms).
// The caller verifies CPU parity of the D2H buffer.
extern "C" double uo_cuda_useful_work(int ms, float* host_out, size_t n) {
    void *d_out = nullptr, *d_in = nullptr;
    const size_t bytes = n * sizeof(float);
    for (size_t i = 0; i < n; ++i) host_out[i] = static_cast<float>(i % 1024);
    double time = -1.0;
    if (uo_cuda_alloc(&d_out, bytes) && uo_cuda_alloc(&d_in, bytes)) {
        time = timed([&] {
            if (!good(cudaMemcpy(d_in, host_out, bytes, cudaMemcpyHostToDevice))) return false;
            std::memset(host_out, 0, bytes);
            return run_kernels(ms, static_cast<float*>(d_out), static_cast<const float*>(d_in), static_cast<long long>(n)) &&
                   good(cudaMemcpy(host_out, d_out, bytes, cudaMemcpyDeviceToHost));
        });
    }
    if (d_in && !uo_cuda_free(d_in)) time = -1.0;
    if (d_out && !uo_cuda_free(d_out)) time = -1.0;
    return time;
}
