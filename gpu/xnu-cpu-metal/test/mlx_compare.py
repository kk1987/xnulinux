# SPDX-License-Identifier: GPL-2.0-or-later
"""MLX on the Metal plug-in against MLX on the CPU: the same operation on the same input, by the largest relative
difference. In the guest, with `pip install mlx numpy`: python3 mlx_compare.py"""
import sys
import mlx.core as mx
import numpy as np

rng = np.random.default_rng(1)
f32, f16, bf16 = mx.float32, mx.float16, mx.bfloat16


def arr(shape, dtype=f32):
    return mx.array(rng.standard_normal(shape).astype(np.float32)).astype(dtype)


cases = {}
for dt, name in ((f32, "f32"), (f16, "f16"), (bf16, "bf16")):
    for n in (1, 7, 32, 33, 64, 200, 512):
        a, b = arr((n, 96), dt), arr((96, n), dt)
        cases[f"matmul {name} {n}x96x{n}"] = lambda s, a=a, b=b: mx.matmul(a, b, stream=s)
    a = arr((130, 257), dt)
    cases[f"softmax {name}"] = lambda s, a=a: mx.softmax(a, axis=-1, stream=s)
    cases[f"sum {name}"] = lambda s, a=a: mx.sum(a, axis=0, stream=s)
    cases[f"cumsum {name}"] = lambda s, a=a: mx.cumsum(a, axis=1, stream=s)
    cases[f"exp {name}"] = lambda s, a=a: mx.exp(a, stream=s)
    cases[f"tanh {name}"] = lambda s, a=a: mx.tanh(a, stream=s)
    cases[f"sort {name}"] = lambda s, a=a: mx.sort(a, axis=1, stream=s)
    cases[f"layer_norm {name}"] = lambda s, a=a: mx.fast.layer_norm(a, None, None, 1e-5, stream=s)
    r = arr((1, 4, 40, 64), dt)
    cases[f"rope {name}"] = lambda s, r=r: mx.fast.rope(r, 64, traditional=False, base=10000, scale=1, offset=0, stream=s)
    q, k = arr((1, 4, 40, 64), dt), arr((1, 4, 300, 64), dt)
    cases[f"attention {name}"] = lambda s, q=q, k=k: mx.fast.scaled_dot_product_attention(q, k, k, scale=0.125, stream=s)
    c, w = arr((1, 32, 32, 8), dt), arr((16, 3, 3, 8), dt)
    cases[f"conv2d {name}"] = lambda s, c=c, w=w: mx.conv2d(c, w, padding=1, stream=s)
    m, x = arr((64, 256), dt), arr((20, 256), dt)
    for bits in (4, 8):
        qm = mx.quantize(m, 64, bits, stream=mx.cpu)
        cases[f"quantized matmul {name} {bits} bit"] = \
            lambda s, x=x, q=qm, b=bits: mx.quantized_matmul(x, *q, transpose=True, group_size=64, bits=b, stream=s)
i = mx.array(rng.integers(-1000, 1000, (300, 70), dtype=np.int32))
cases["sort i32"] = lambda s: mx.sort(i, axis=0, stream=s)
cases["argmax i32"] = lambda s: mx.argmax(i, axis=1, stream=s)
cases["cumsum i32"] = lambda s: mx.cumsum(i, axis=0, stream=s)
z = arr((8, 1024))
cases["rfft"] = lambda s: mx.abs(mx.fft.rfft(z, stream=s), stream=s)

limit = {"f32": 1e-3, "f16": 2e-2, "bf16": 1e-1}
bad = 0
for name, op in cases.items():
    try:
        out = [np.array(op(s).astype(f32, stream=mx.cpu)) for s in (mx.cpu, mx.gpu)]
    except Exception as e:
        print(f"FAIL  {name}: {str(e)[:160]}"); bad += 1; continue
    d = float(np.max(np.abs(out[0] - out[1])) / (np.max(np.abs(out[0])) + 1e-9))
    lim = next((limit[t] for t in name.split() if t in limit), 1e-3)
    ok = d <= lim
    bad += not ok
    print(f"{'ok  ' if ok else 'FAIL'}  {name}: {d:.2g}")
print(f"{len(cases)} cases, {bad} failed")
sys.exit(bad != 0)
