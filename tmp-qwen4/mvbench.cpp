// SPDX-License-Identifier: MIT
// Times matrix times vector, one after another, and compares with the CPU: mvbench [text in the GPU's description]
// Set GGML_METAL_CONCURRENCY_DISABLE=1, so that each waits for the one before.
#include "ggml.h"
#include "ggml-alloc.h"
#include "ggml-backend.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
struct shape { ggml_type type; int cols, rows, experts; };
int main(int argc, char ** argv) {
    ggml_backend_load_all();
    ggml_backend_dev_t dev = nullptr;
    for (size_t i = 0; i < ggml_backend_dev_count(); i++) {
        auto * d = ggml_backend_dev_get(i);
        if (argc > 1 ? strstr(ggml_backend_dev_description(d), argv[1]) != nullptr : !dev) dev = d;
    }
    if (!dev) { puts("no such device"); return 1; }
    printf("%s\n", ggml_backend_dev_description(dev));
    ggml_backend_t gpu = ggml_backend_dev_init(dev, nullptr), cpu = ggml_backend_init_by_type(GGML_BACKEND_DEVICE_TYPE_CPU, nullptr);
    const shape shapes[] = {
        { GGML_TYPE_Q8_0, 8192, 260, 0 }, { GGML_TYPE_Q8_0, 8192, 256, 0 }, { GGML_TYPE_Q8_0, 2048, 512, 0 }, { GGML_TYPE_Q8_0, 512, 2048, 0 },
        { GGML_TYPE_Q8_0, 2304, 100, 0 }, { GGML_TYPE_Q8_0, 2048, 64, 0 }, { GGML_TYPE_Q8_0, 256, 8192, 0 }, { GGML_TYPE_Q8_0, 2048, 12288, 0 },
        { GGML_TYPE_Q4_K, 8192, 260, 0 }, { GGML_TYPE_Q4_K, 2048, 12288, 0 }, { GGML_TYPE_Q6_K, 4096, 2048, 0 }, { GGML_TYPE_Q6_K, 2048, 8192, 0 },
        { GGML_TYPE_Q5_K, 2048, 32768, 0 }, { GGML_TYPE_Q5_K, 8192, 260, 0 }, { GGML_TYPE_BF16, 2048, 512, 0 }, { GGML_TYPE_F32, 2048, 256, 0 },
        { GGML_TYPE_IQ2_XXS, 2048, 512, 64 }, { GGML_TYPE_IQ2_XS, 512, 2048, 64 }, { GGML_TYPE_IQ3_XXS, 2048, 512, 64 }, { GGML_TYPE_IQ3_XXS, 512, 2048, 64 }, { GGML_TYPE_IQ2_XXS, 512, 2048, 64 },
        { GGML_TYPE_IQ2_XS, 2048, 512, 64 }, { GGML_TYPE_IQ2_S, 2048, 512, 64 }, { GGML_TYPE_IQ2_S, 512, 2048, 64 }, { GGML_TYPE_IQ4_XS, 2048, 512, 64 },
        { GGML_TYPE_Q5_K, 512, 2048, 64 }, { GGML_TYPE_Q4_K, 2048, 512, 64 },
    };
    for (const shape & s : shapes) {
        const int mats = s.experts ? 4 : s.rows > 8192 ? 4 : 16, nodes = 200, ne = s.experts ? s.experts : 1;
        std::vector<float> w((size_t) s.cols*s.rows), im(s.cols, 1.0f), x(s.cols);
        srand(1);
        for (auto & v : w) v = (float) rand()/RAND_MAX - 0.5f;
        for (auto & v : x) v = (float) rand()/RAND_MAX - 0.5f;
        const size_t row = ggml_row_size(s.type, s.cols);
        std::vector<char> q(row*s.rows);
        ggml_quantize_init(s.type);
        ggml_quantize_chunk(s.type, w.data(), q.data(), 0, s.rows, s.cols, im.data());
        std::vector<float> res[2];
        double us = 0;
        for (int c = 0; c < 2; c++) {
            ggml_backend_t b = c ? cpu : gpu;
            const int nm = c ? 1 : mats, nn = c ? 1 : nodes;
            auto * ctx = ggml_init({ ggml_tensor_overhead()*(nn*2 + 64) + ggml_graph_overhead(), nullptr, true });
            std::vector<ggml_tensor *> m;
            for (int i = 0; i < nm; i++) m.push_back(s.experts ? ggml_new_tensor_3d(ctx, s.type, s.cols, s.rows, ne) : ggml_new_tensor_2d(ctx, s.type, s.cols, s.rows));
            auto * v   = s.experts ? ggml_new_tensor_3d(ctx, GGML_TYPE_F32, s.cols, 1, 1) : ggml_new_tensor_2d(ctx, GGML_TYPE_F32, s.cols, 1);
            auto * ids = s.experts ? ggml_new_tensor_2d(ctx, GGML_TYPE_I32, 8, 1) : nullptr;
            auto * gf = ggml_new_graph(ctx);
            ggml_tensor * last = nullptr;
            for (int i = 0; i < nn; i++) {
                last = s.experts ? ggml_mul_mat_id(ctx, m[i%nm], v, ids) : ggml_mul_mat(ctx, m[i%nm], v);
                ggml_build_forward_expand(gf, last);
            }
            auto * buf = ggml_backend_alloc_ctx_tensors(ctx, b);
            if (!buf) { puts("no memory"); return 1; }
            for (auto * t : m) for (int e = 0; e < ne; e++) ggml_backend_tensor_set(t, q.data(), e*q.size(), q.size());
            ggml_backend_tensor_set(v, x.data(), 0, x.size()*4);
            if (ids) { int32_t id[8]; for (int i = 0; i < 8; i++) id[i] = (i*37 + 5)%ne; ggml_backend_tensor_set(ids, id, 0, sizeof(id)); }
            for (int r = 0; r < (c ? 1 : 6); r++) {
                const auto t0 = std::chrono::steady_clock::now();
                if (ggml_backend_graph_compute(b, gf) != GGML_STATUS_SUCCESS) { puts("failed"); return 1; }
                const double t = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count()/nn;
                if (!c && (r == 1 || (r > 1 && t < us))) us = t;
            }
            res[c].resize(ggml_nelements(last));
            ggml_backend_tensor_get(last, res[c].data(), 0, ggml_nbytes(last));
            ggml_backend_buffer_free(buf); ggml_free(ctx);
        }
        double e = 0, n = 0;
        for (size_t i = 0; i < res[0].size(); i++) { const double d = res[0][i] - res[1][i]; e += d*d; n += (double) res[1][i]*res[1][i]; }
        const double mb = row*s.rows*(s.experts ? 8 : 1)/1e6;
        printf("%-8s %5d x %5d %s %7.2f us  %6.2f MB  %6.0f GB/s  error %.2e%s\n", ggml_type_name(s.type), s.cols, s.rows, s.experts ? "x8 experts" : "          ", us, mb, mb*1e3/us, e/n, e/n < 1e-4 ? "" : "  WRONG?");
        fflush(stdout);
    }
}
