// SPDX-License-Identifier: MIT
// Decodes a prompt and then single tokens, and writes all logits to a file: logits <model> <layers on the GPU> <file>
#include "llama.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
int main(int argc, char ** argv) {
    if (argc < 4) return 2;
    llama_backend_init();
    auto mp = llama_model_default_params();
    mp.n_gpu_layers = atoi(argv[2]);
    auto * model = llama_model_load_from_file(argv[1], mp);
    if (!model) return 3;
    auto cp = llama_context_default_params();
    cp.n_ctx = 512; cp.no_perf = true;
    if (!mp.n_gpu_layers) { cp.offload_kqv = false; cp.op_offload = false; }
    auto * ctx = llama_init_from_model(model, cp);
    if (!ctx) return 4;
    const int n_vocab = llama_vocab_n_tokens(llama_model_get_vocab(model));
    FILE * f = fopen(argv[3], "wb");
    std::vector<llama_token> prompt;
    for (int i = 0; i < 24; i++) prompt.push_back((i*37 + 11) % n_vocab);
    if (llama_decode(ctx, llama_batch_get_one(prompt.data(), prompt.size()))) return 5;
    fwrite(llama_get_logits_ith(ctx, -1), 4, n_vocab, f);
    for (int i = 0; i < 40; i++) {
        llama_token t = (i*53 + 7) % n_vocab;
        if (llama_decode(ctx, llama_batch_get_one(&t, 1))) return 6;
        fwrite(llama_get_logits_ith(ctx, -1), 4, n_vocab, f);
    }
    fclose(f);
}
