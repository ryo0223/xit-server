#!/usr/bin/env node
/**
 * Train a tiny 5-layer FSRCNN-s (d=8, s=4, m=1) 2x residual super-resolution model
 * on 100% synthetic/procedural CC0 HR/LR image pairs, using Float32Array + Adam.
 *
 * Architecture (residual learning: HR_pred = Bilinear2x(LR) + Net(LR)):
 *   L1: Conv2d(1 -> 8, k=5, pad=2) + PReLU(8)
 *   L2: Conv2d(8 -> 4, k=1, pad=0) + PReLU(4)
 *   L3: Conv2d(4 -> 4, k=3, pad=1) + PReLU(4)
 *   L4: Conv2d(4 -> 8, k=1, pad=0) + PReLU(8)
 *   L5: Conv2d(8 -> 4, k=3, pad=1) -> 2x2 subpixel residual (r00, r01, r10, r11)
 *
 * License: MIT (original weights trained from scratch on procedural CC0 data).
 */

import fs from 'fs';
import path from 'path';
import { fileURLToPath } from 'url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));

function makeRng(seed) {
  let s = seed >>> 0;
  return () => {
    s = (s * 1664525 + 1013904223) >>> 0;
    return s / 4294967296;
  };
}

function randn(rng) {
  const u1 = Math.max(1e-7, rng());
  const u2 = rng();
  return Math.sqrt(-2 * Math.log(u1)) * Math.cos(2 * Math.PI * u2);
}

class Conv2d {
  constructor(cin, cout, k, pad, rng, scale = 1.0) {
    this.cin = cin;
    this.cout = cout;
    this.k = k;
    this.pad = pad;
    const fanIn = cin * k * k;
    const std = scale * Math.sqrt(2.0 / fanIn);
    this.w = new Float32Array(cout * cin * k * k);
    for (let i = 0; i < this.w.length; i++) this.w[i] = randn(rng) * std;
    this.b = new Float32Array(cout);
    this.dw = new Float32Array(this.w.length);
    this.db = new Float32Array(cout);
  }

  forward(x, N, H, W) {
    this.x = x;
    this.N = N;
    this.H = H;
    this.W = W;
    const { cin, cout, k, pad, w, b } = this;
    const HW = H * W;
    const out = new Float32Array(N * cout * HW);
    for (let n = 0; n < N; n++) {
      const xBase = n * cin * HW;
      const oBase = n * cout * HW;
      for (let co = 0; co < cout; co++) {
        const bias = b[co];
        const wCo = co * cin * k * k;
        const oCo = oBase + co * HW;
        for (let y = 0; y < H; y++) {
          for (let x0 = 0; x0 < W; x0++) {
            let sum = bias;
            for (let ci = 0; ci < cin; ci++) {
              const xCi = xBase + ci * HW;
              const wCi = wCo + ci * k * k;
              for (let ky = 0; ky < k; ky++) {
                const sy = Math.min(H - 1, Math.max(0, y + ky - pad));
                const row = xCi + sy * W;
                const wRow = wCi + ky * k;
                for (let kx = 0; kx < k; kx++) {
                  const sx = Math.min(W - 1, Math.max(0, x0 + kx - pad));
                  sum += x[row + sx] * w[wRow + kx];
                }
              }
            }
            out[oCo + y * W + x0] = sum;
          }
        }
      }
    }
    return out;
  }

  backward(dout) {
    const { cin, cout, k, pad, w, x, N, H, W, dw, db } = this;
    const HW = H * W;
    dw.fill(0);
    db.fill(0);
    const dx = new Float32Array(x.length);
    for (let n = 0; n < N; n++) {
      const xBase = n * cin * HW;
      const oBase = n * cout * HW;
      for (let co = 0; co < cout; co++) {
        const wCo = co * cin * k * k;
        const oCo = oBase + co * HW;
        let bAcc = 0;
        for (let y = 0; y < H; y++) {
          for (let x0 = 0; x0 < W; x0++) {
            const g = dout[oCo + y * W + x0];
            bAcc += g;
            for (let ci = 0; ci < cin; ci++) {
              const xCi = xBase + ci * HW;
              const wCi = wCo + ci * k * k;
              for (let ky = 0; ky < k; ky++) {
                const sy = Math.min(H - 1, Math.max(0, y + ky - pad));
                const row = xCi + sy * W;
                const wRow = wCi + ky * k;
                for (let kx = 0; kx < k; kx++) {
                  const sx = Math.min(W - 1, Math.max(0, x0 + kx - pad));
                  const idx = row + sx;
                  const wIdx = wRow + kx;
                  dw[wIdx] += g * x[idx];
                  dx[idx] += g * w[wIdx];
                }
              }
            }
          }
        }
        db[co] += bAcc;
      }
    }
    return dx;
  }
}

class PReLU {
  constructor(c, init = 0.25) {
    this.c = c;
    this.a = new Float32Array(c).fill(init);
    this.da = new Float32Array(c);
  }
  forward(x, N, H, W) {
    this.x = x;
    this.N = N;
    this.HW = H * W;
    const out = new Float32Array(x.length);
    const { c, a, HW } = this;
    for (let n = 0; n < N; n++) {
      for (let ch = 0; ch < c; ch++) {
        const alpha = a[ch];
        const base = (n * c + ch) * HW;
        for (let i = 0; i < HW; i++) {
          const v = x[base + i];
          out[base + i] = v >= 0 ? v : alpha * v;
        }
      }
    }
    return out;
  }
  backward(dout) {
    const { x, N, c, a, da, HW } = this;
    da.fill(0);
    const dx = new Float32Array(x.length);
    for (let n = 0; n < N; n++) {
      for (let ch = 0; ch < c; ch++) {
        const alpha = a[ch];
        const base = (n * c + ch) * HW;
        let daAcc = 0;
        for (let i = 0; i < HW; i++) {
          const v = x[base + i];
          const g = dout[base + i];
          if (v >= 0) {
            dx[base + i] = g;
          } else {
            dx[base + i] = g * alpha;
            daAcc += g * v;
          }
        }
        da[ch] += daAcc;
      }
    }
    return dx;
  }
}

function bilinear2x(lr, N, H, W) {
  const H2 = H * 2, W2 = W * 2;
  const out = new Float32Array(N * H2 * W2);
  for (let n = 0; n < N; n++) {
    const sBase = n * H * W;
    const dBase = n * H2 * W2;
    for (let y = 0; y < H2; y++) {
      const fy = (y + 0.5) * 0.5 - 0.5;
      const y0 = Math.max(0, Math.min(H - 1, Math.floor(fy)));
      const y1 = Math.max(0, Math.min(H - 1, y0 + 1));
      const wy = Math.max(0, Math.min(1, fy - y0));
      for (let x = 0; x < W2; x++) {
        const fx = (x + 0.5) * 0.5 - 0.5;
        const x0 = Math.max(0, Math.min(W - 1, Math.floor(fx)));
        const x1 = Math.max(0, Math.min(W - 1, x0 + 1));
        const wx = Math.max(0, Math.min(1, fx - x0));
        const v00 = lr[sBase + y0 * W + x0];
        const v01 = lr[sBase + y0 * W + x1];
        const v10 = lr[sBase + y1 * W + x0];
        const v11 = lr[sBase + y1 * W + x1];
        const top = v00 * (1 - wx) + v01 * wx;
        const bot = v10 * (1 - wx) + v11 * wx;
        out[dBase + y * W2 + x] = top * (1 - wy) + bot * wy;
      }
    }
  }
  return out;
}

function makeSyntheticBatch(N, hrSz, rng) {
  const lrSz = hrSz >> 1;
  const hr = new Float32Array(N * hrSz * hrSz);
  const lr = new Float32Array(N * lrSz * lrSz);
  for (let b = 0; b < N; b++) {
    const base = 0.08 + 0.27 * rng();
    const gx = (rng() - 0.5) * 0.006;
    const gy = (rng() - 0.5) * 0.006;
    const off = b * hrSz * hrSz;
    for (let y = 0; y < hrSz; y++) {
      for (let x = 0; x < hrSz; x++) {
        hr[off + y * hrSz + x] = base + gx * (x - hrSz / 2) + gy * (y - hrSz / 2);
      }
    }
    const nShapes = 5 + Math.floor(rng() * 6);
    for (let s = 0; s < nShapes; s++) {
      const ang = rng() * Math.PI;
      const ca = Math.cos(ang), sa = Math.sin(ang);
      const cx = 4 + rng() * (hrSz - 8);
      const cy = 4 + rng() * (hrSz - 8);
      const w = 1.0 + rng() * 5.0;
      const h = 6.0 + rng() * 24.0;
      const val = 0.15 + 0.80 * rng();
      for (let y = 0; y < hrSz; y++) {
        for (let x = 0; x < hrSz; x++) {
          const dx = Math.abs((x - cx) * ca + (y - cy) * sa);
          const dy = Math.abs(-(x - cx) * sa + (y - cy) * ca);
          const mx = Math.max(0, Math.min(1, 0.5 - (dx - w) * 1.5));
          const my = Math.max(0, Math.min(1, 0.5 - (dy - h) * 1.5));
          const m = mx * my;
          if (m > 0) {
            const idx = off + y * hrSz + x;
            hr[idx] = hr[idx] * (1 - m) + val * m;
          }
        }
      }
    }
    if (rng() < 0.5) {
      const cx = 8 + rng() * (hrSz - 16);
      const cy = 8 + rng() * (hrSz - 16);
      const freq = 0.25 + 0.45 * rng();
      const amp = 0.08 + 0.16 * rng();
      for (let y = 0; y < hrSz; y++) {
        for (let x = 0; x < hrSz; x++) {
          const r = Math.hypot(x - cx, y - cy);
          hr[off + y * hrSz + x] += amp * Math.sin(r * freq) * Math.exp(-r / 22.0);
        }
      }
    }
    for (let i = 0; i < hrSz * hrSz; i++) {
      hr[off + i] = Math.max(0.05, Math.min(0.95, hr[off + i]));
    }
    // 2x2 box downsample
    const lOff = b * lrSz * lrSz;
    for (let y = 0; y < lrSz; y++) {
      for (let x = 0; x < lrSz; x++) {
        const y2 = y * 2, x2 = x * 2;
        lr[lOff + y * lrSz + x] = 0.25 * (
          hr[off + y2 * hrSz + x2] +
          hr[off + y2 * hrSz + x2 + 1] +
          hr[off + (y2 + 1) * hrSz + x2] +
          hr[off + (y2 + 1) * hrSz + x2 + 1]
        );
      }
    }
  }
  return { lr, hr };
}

function psnr(a, b) {
  let mse = 0;
  for (let i = 0; i < a.length; i++) {
    const d = a[i] - b[i];
    mse += d * d;
  }
  mse /= a.length;
  return mse < 1e-12 ? 99 : 10 * Math.log10(1 / mse);
}

const rng = makeRng(42);
const c1 = new Conv2d(1, 8, 5, 2, rng);
const p1 = new PReLU(8);
const c2 = new Conv2d(8, 4, 1, 0, rng);
const p2 = new PReLU(4);
const c3 = new Conv2d(4, 4, 3, 1, rng);
const p3 = new PReLU(4);
const c4 = new Conv2d(4, 8, 1, 0, rng);
const p4 = new PReLU(8);
const c5 = new Conv2d(8, 4, 3, 1, rng, 0.05);

const paramPairs = [
  ['c1_w', c1.w, c1.dw], ['c1_b', c1.b, c1.db], ['p1_a', p1.a, p1.da],
  ['c2_w', c2.w, c2.dw], ['c2_b', c2.b, c2.db], ['p2_a', p2.a, p2.da],
  ['c3_w', c3.w, c3.dw], ['c3_b', c3.b, c3.db], ['p3_a', p3.a, p3.da],
  ['c4_w', c4.w, c4.dw], ['c4_b', c4.b, c4.db], ['p4_a', p4.a, p4.da],
  ['c5_w', c5.w, c5.dw], ['c5_b', c5.b, c5.db],
];
const adamM = paramPairs.map(([, p]) => new Float32Array(p.length));
const adamV = paramPairs.map(([, p]) => new Float32Array(p.length));

const valN = 24, hrSz = 48, lrSz = 24;
const val = makeSyntheticBatch(valN, hrSz, makeRng(1234));
const valBilin = bilinear2x(val.lr, valN, lrSz, lrSz);
console.log(`Baseline Bilinear val PSNR: ${psnr(valBilin, val.hr).toFixed(3)} dB`);

function forwardNet(lr, N, H, W) {
  let x = p1.forward(c1.forward(lr, N, H, W), N, H, W);
  x = p2.forward(c2.forward(x, N, H, W), N, H, W);
  x = p3.forward(c3.forward(x, N, H, W), N, H, W);
  x = p4.forward(c4.forward(x, N, H, W), N, H, W);
  return c5.forward(x, N, H, W);
}

function addSubpixel(base, res, N, H, W) {
  const H2 = H * 2, W2 = W * 2, HW = H * W;
  const out = new Float32Array(base.length);
  for (let n = 0; n < N; n++) {
    const rBase = n * 4 * HW;
    const oBase = n * H2 * W2;
    for (let y = 0; y < H; y++) {
      for (let x = 0; x < W; x++) {
        const idx = y * W + x;
        const y2 = y * 2, x2 = x * 2;
        const i00 = oBase + y2 * W2 + x2;
        const i01 = i00 + 1;
        const i10 = oBase + (y2 + 1) * W2 + x2;
        const i11 = i10 + 1;
        out[i00] = base[i00] + res[rBase + 0 * HW + idx];
        out[i01] = base[i01] + res[rBase + 1 * HW + idx];
        out[i10] = base[i10] + res[rBase + 2 * HW + idx];
        out[i11] = base[i11] + res[rBase + 3 * HW + idx];
      }
    }
  }
  return out;
}

const t0 = Date.now();
const steps = 200, batchN = 12, lrRate = 4e-3;
for (let step = 1; step <= steps; step++) {
  const { lr, hr } = makeSyntheticBatch(batchN, hrSz, rng);
  const base = bilinear2x(lr, batchN, lrSz, lrSz);
  const res = forwardNet(lr, batchN, lrSz, lrSz);
  const pred = addSubpixel(base, res, batchN, lrSz, lrSz);

  const dpred = new Float32Array(pred.length);
  const invN = 2.0 / pred.length;
  let mse = 0;
  for (let i = 0; i < pred.length; i++) {
    const d = pred[i] - hr[i];
    mse += d * d;
    dpred[i] = invN * d;
  }
  mse /= pred.length;

  const HW = lrSz * lrSz;
  const dres = new Float32Array(batchN * 4 * HW);
  for (let n = 0; n < batchN; n++) {
    const rBase = n * 4 * HW;
    const oBase = n * hrSz * hrSz;
    for (let y = 0; y < lrSz; y++) {
      for (let x = 0; x < lrSz; x++) {
        const idx = y * lrSz + x;
        const y2 = y * 2, x2 = x * 2;
        dres[rBase + 0 * HW + idx] = dpred[oBase + y2 * hrSz + x2];
        dres[rBase + 1 * HW + idx] = dpred[oBase + y2 * hrSz + x2 + 1];
        dres[rBase + 2 * HW + idx] = dpred[oBase + (y2 + 1) * hrSz + x2];
        dres[rBase + 3 * HW + idx] = dpred[oBase + (y2 + 1) * hrSz + x2 + 1];
      }
    }
  }

  let dx = c5.backward(dres);
  dx = c4.backward(p4.backward(dx));
  dx = c3.backward(p3.backward(dx));
  dx = c2.backward(p2.backward(dx));
  c1.backward(p1.backward(dx));

  const curLr = lrRate * (0.1 + 0.9 * 0.5 * (1 + Math.cos(Math.PI * step / steps)));
  const b1 = 0.9, b2 = 0.999, eps = 1e-8;
  const b1c = 1 - Math.pow(b1, step), b2c = 1 - Math.pow(b2, step);
  for (let i = 0; i < paramPairs.length; i++) {
    const p = paramPairs[i][1], g = paramPairs[i][2];
    const m = adamM[i], v = adamV[i];
    for (let j = 0; j < p.length; j++) {
      m[j] = b1 * m[j] + (1 - b1) * g[j];
      v[j] = b2 * v[j] + (1 - b2) * g[j] * g[j];
      p[j] -= curLr * (m[j] / b1c) / (Math.sqrt(v[j] / b2c) + eps);
    }
  }

  if (step % 40 === 0 || step === steps) {
    const vres = forwardNet(val.lr, valN, lrSz, lrSz);
    const vpred = addSubpixel(valBilin, vres, valN, lrSz, lrSz);
    for (let i = 0; i < vpred.length; i++) vpred[i] = Math.max(0, Math.min(1, vpred[i]));
    console.log(`step ${String(step).padStart(3)}/${steps}: mse=${mse.toFixed(6)} val_psnr=${psnr(vpred, val.hr).toFixed(3)} dB elapsed=${((Date.now() - t0) / 1000).toFixed(1)}s`);
  }
}

const outDir = path.join(__dirname, '..', 'weights');
fs.mkdirSync(outDir, { recursive: true });
const outPath = path.join(outDir, 'fsrcnn_s_2x.json');
const weights = {};
let totalParams = 0;
for (const [name, arr] of paramPairs) {
  totalParams += arr.length;
  weights[name] = Array.from(arr, v => Math.round(v * 1e6) / 1e6);
}
const payload = {
  architecture: 'FSRCNN-s-2x-residual',
  license: 'MIT',
  provenance: 'Trained from scratch in Node.js Float32Array on 100% synthetic procedural CC0 HR/LR pairs (no external datasets, no test-video leakage).',
  config: { d: 8, s: 4, m: 1, scale: 2 },
  total_params: totalParams,
  weights,
};
fs.writeFileSync(outPath, JSON.stringify(payload));
console.log(`Saved ${totalParams} params to ${outPath} (${fs.statSync(outPath).size} bytes)`);
