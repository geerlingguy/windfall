# SPDX-License-Identifier: MIT
# Joins the pairs of weights that the real Qwen4 files keep as one: merge.py <llama.cpp> <in> <out>
import sys; sys.path.insert(0, sys.argv[1] + '/gguf-py')
import numpy as np, gguf
r = gguf.GGUFReader(sys.argv[2]); w = gguf.GGUFWriter(sys.argv[3], 'qwen4exp')
for k, f in r.fields.items():
    if k.startswith('GGUF.') or k == 'general.architecture': continue
    v = f.contents()
    if f.types[0] == gguf.GGUFValueType.ARRAY: w.add_key_value(k, v, f.types[0], f.types[-1])
    else: w.add_key_value(k, v, f.types[0])
T = {t.name: t for t in r.tensors}; done = set()
pairs = {'hc_attn_down': ('hc_attn_inject', 'hc_attn_down_inject'), 'hc_ffn_down': ('hc_ffn_inject', 'hc_ffn_down_inject'),
         'attn_qkv': ('attn_gate', 'attn_qkv_gate'), 'ssm_beta': ('ssm_alpha', 'ssm_beta_alpha')}
for n, t in T.items():
    if n in done: continue
    p = n.split('.')
    if p[0] == 'blk' and p[2] in pairs and (o := '.'.join([p[0], p[1], pairs[p[2]][0], p[3]])) in T:
        w.add_tensor('.'.join([p[0], p[1], pairs[p[2]][1], p[3]]), np.concatenate([x.data.reshape(-1, x.data.shape[-1]) for x in (t, T[o])])); done.add(o)
    elif any(p[0] == 'blk' and p[2] == b and '.'.join([p[0], p[1], a, p[3]]) in T for a, (b, _) in pairs.items()): continue
    else: w.add_tensor(n, np.array(t.data), raw_dtype=t.tensor_type)
w.write_header_to_file(); w.write_kv_data_to_file(); w.write_tensors_to_file(); w.close()
