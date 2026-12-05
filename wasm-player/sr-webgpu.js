// WebGPU FSRCNN-s 2x Super-Resolution Renderer for the 8100 MPEG-2 player.
// Implements a 5-layer residual FSRCNN-s (d=8, s=4, m=1) in WGSL compute shaders
// for 720x540 -> 1440x1080 luma upscaling, with hardware bilinear chroma & BT.709 YUV->RGB.

const STAGE1_WGSL = /* wgsl */ `
struct Params {
  lr_w: u32,
  lr_h: u32,
  hr_w: u32,
  hr_h: u32,
};

@group(0) @binding(0) var<uniform> params: Params;
@group(0) @binding(1) var<storage, read> w: array<f32>;
@group(0) @binding(2) var texY: texture_2d<f32>;
@group(0) @binding(3) var<storage, read_write> feat4: array<vec4<f32>>;

@compute @workgroup_size(16, 16)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= params.lr_w || gid.y >= params.lr_h) {
    return;
  }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let max_x = i32(params.lr_w) - 1;
  let max_y = i32(params.lr_h) - 1;

  // L1: Conv 5x5 (1 -> 8), c1_w at 0..200, c1_b at 200..208
  var f8 = array<f32, 8>(
    w[200], w[201], w[202], w[203],
    w[204], w[205], w[206], w[207]
  );

  for (var ky = 0; ky < 5; ky++) {
    let sy = clamp(y + ky - 2, 0, max_y);
    for (var kx = 0; kx < 5; kx++) {
      let sx = clamp(x + kx - 2, 0, max_x);
      let v = textureLoad(texY, vec2<i32>(sx, sy), 0).r;
      let kidx = u32(ky * 5 + kx);
      f8[0] += v * w[kidx];
      f8[1] += v * w[25u + kidx];
      f8[2] += v * w[50u + kidx];
      f8[3] += v * w[75u + kidx];
      f8[4] += v * w[100u + kidx];
      f8[5] += v * w[125u + kidx];
      f8[6] += v * w[150u + kidx];
      f8[7] += v * w[175u + kidx];
    }
  }

  // PReLU(8): p1_a at 208..216
  for (var i = 0u; i < 8u; i++) {
    if (f8[i] < 0.0) {
      f8[i] *= w[208u + i];
    }
  }

  // L2: Conv 1x1 (8 -> 4), c2_w at 216..248, c2_b at 248..252, p2_a at 252..256
  let a0 = vec4<f32>(f8[0], f8[1], f8[2], f8[3]);
  let a1 = vec4<f32>(f8[4], f8[5], f8[6], f8[7]);
  var out4: vec4<f32>;
  for (var co = 0u; co < 4u; co++) {
    let wb = 216u + co * 8u;
    let w0 = vec4<f32>(w[wb], w[wb + 1u], w[wb + 2u], w[wb + 3u]);
    let w1 = vec4<f32>(w[wb + 4u], w[wb + 5u], w[wb + 6u], w[wb + 7u]);
    var s = w[248u + co] + dot(a0, w0) + dot(a1, w1);
    if (s < 0.0) {
      s *= w[252u + co];
    }
    out4[co] = s;
  }

  feat4[gid.y * params.lr_w + gid.x] = out4;
}
`;

const STAGE2_WGSL = /* wgsl */ `
struct Params {
  lr_w: u32,
  lr_h: u32,
  hr_w: u32,
  hr_h: u32,
};

@group(0) @binding(0) var<uniform> params: Params;
@group(0) @binding(1) var<storage, read> w: array<f32>;
@group(0) @binding(2) var<storage, read> feat4: array<vec4<f32>>;
@group(0) @binding(3) var<storage, read_write> feat8: array<vec4<f32>>;

@compute @workgroup_size(16, 16)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= params.lr_w || gid.y >= params.lr_h) {
    return;
  }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let max_x = i32(params.lr_w) - 1;
  let max_y = i32(params.lr_h) - 1;

  // L3: Conv 3x3 (4 -> 4), c3_w at 256..400, c3_b at 400..404, p3_a at 404..408
  var f4 = vec4<f32>(w[400], w[401], w[402], w[403]);
  for (var ky = 0; ky < 3; ky++) {
    let sy = clamp(y + ky - 1, 0, max_y);
    for (var kx = 0; kx < 3; kx++) {
      let sx = clamp(x + kx - 1, 0, max_x);
      let inp = feat4[u32(sy) * params.lr_w + u32(sx)];
      let kidx = u32(ky * 3 + kx);
      for (var co = 0u; co < 4u; co++) {
        let base = 256u + co * 36u + kidx;
        let wv = vec4<f32>(w[base], w[base + 9u], w[base + 18u], w[base + 27u]);
        f4[co] += dot(inp, wv);
      }
    }
  }
  let pa = vec4<f32>(w[404], w[405], w[406], w[407]);
  f4 = select(f4 * pa, f4, f4 >= vec4<f32>(0.0));

  // L4: Conv 1x1 (4 -> 8), c4_w at 408..440, c4_b at 440..448, p4_a at 448..456
  var out0 = vec4<f32>(0.0);
  var out1 = vec4<f32>(0.0);
  for (var co = 0u; co < 4u; co++) {
    let wb0 = 408u + co * 4u;
    var s0 = w[440u + co] + dot(f4, vec4<f32>(w[wb0], w[wb0 + 1u], w[wb0 + 2u], w[wb0 + 3u]));
    if (s0 < 0.0) { s0 *= w[448u + co]; }
    out0[co] = s0;

    let wb1 = 408u + (co + 4u) * 4u;
    var s1 = w[444u + co] + dot(f4, vec4<f32>(w[wb1], w[wb1 + 1u], w[wb1 + 2u], w[wb1 + 3u]));
    if (s1 < 0.0) { s1 *= w[452u + co]; }
    out1[co] = s1;
  }

  let idx = (gid.y * params.lr_w + gid.x) * 2u;
  feat8[idx] = out0;
  feat8[idx + 1u] = out1;
}
`;

const STAGE3_WGSL = /* wgsl */ `
struct Params {
  lr_w: u32,
  lr_h: u32,
  hr_w: u32,
  hr_h: u32,
};

@group(0) @binding(0) var<uniform> params: Params;
@group(0) @binding(1) var<storage, read> w: array<f32>;
@group(0) @binding(2) var<storage, read> feat8: array<vec4<f32>>;
@group(0) @binding(3) var texY: texture_2d<f32>;
@group(0) @binding(4) var texU: texture_2d<f32>;
@group(0) @binding(5) var texV: texture_2d<f32>;
@group(0) @binding(6) var linSamp: sampler;
@group(0) @binding(7) var outTex: texture_storage_2d<rgba8unorm, write>;

fn yuv_to_rgb(y_in: f32, u_in: f32, v_in: f32) -> vec3<f32> {
  let y = (y_in - 16.0 / 255.0) * 1.164383;
  let u = u_in - 0.5;
  let v = v_in - 0.5;
  let r = y + 1.792741 * v;
  let g = y - 0.213249 * u - 0.532909 * v;
  let b = y + 2.112402 * u;
  return clamp(vec3<f32>(r, g, b), vec3<f32>(0.0), vec3<f32>(1.0));
}

@compute @workgroup_size(16, 16)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= params.lr_w || gid.y >= params.lr_h) {
    return;
  }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let max_x = i32(params.lr_w) - 1;
  let max_y = i32(params.lr_h) - 1;

  // L5: Conv 3x3 (8 -> 4) subpixel residual, c5_w at 456..744, c5_b at 744..748
  var res = vec4<f32>(w[744], w[745], w[746], w[747]);
  for (var ky = 0; ky < 3; ky++) {
    let sy = clamp(y + ky - 1, 0, max_y);
    for (var kx = 0; kx < 3; kx++) {
      let sx = clamp(x + kx - 1, 0, max_x);
      let idx = (u32(sy) * params.lr_w + u32(sx)) * 2u;
      let in0 = feat8[idx];
      let in1 = feat8[idx + 1u];
      let kidx = u32(ky * 3 + kx);
      for (var co = 0u; co < 4u; co++) {
        let base = 456u + co * 72u + kidx;
        let w0 = vec4<f32>(w[base], w[base + 9u], w[base + 18u], w[base + 27u]);
        let w1 = vec4<f32>(w[base + 36u], w[base + 45u], w[base + 54u], w[base + 63u]);
        res[co] += dot(in0, w0) + dot(in1, w1);
      }
    }
  }

  let inv_hr = vec2<f32>(1.0 / f32(params.hr_w), 1.0 / f32(params.hr_h));
  let hx0 = i32(gid.x * 2u);
  let hy0 = i32(gid.y * 2u);

  // 2x2 subpixel outputs: (0,0), (1,0), (0,1), (1,1)
  let offs = array<vec2<i32>, 4>(
    vec2<i32>(0, 0),
    vec2<i32>(1, 0),
    vec2<i32>(0, 1),
    vec2<i32>(1, 1)
  );
  for (var i = 0u; i < 4u; i++) {
    let hx = hx0 + offs[i].x;
    let hy = hy0 + offs[i].y;
    let uv = (vec2<f32>(f32(hx), f32(hy)) + vec2<f32>(0.5)) * inv_hr;
    let y_base = textureSampleLevel(texY, linSamp, uv, 0.0).r;
    let y_sr = clamp(y_base + res[i], 0.0, 1.0);
    let u_val = textureSampleLevel(texU, linSamp, uv, 0.0).r;
    let v_val = textureSampleLevel(texV, linSamp, uv, 0.0).r;
    let rgb = yuv_to_rgb(y_sr, u_val, v_val);
    textureStore(outTex, vec2<i32>(hx, hy), vec4<f32>(rgb, 1.0));
  }
}
`;

const BLIT_WGSL = /* wgsl */ `
struct VSOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) uv: vec2<f32>,
};

@vertex
fn vs_main(@builtin(vertex_index) vid: u32) -> VSOut {
  var pos = array<vec2<f32>, 3>(
    vec2<f32>(-1.0, -1.0),
    vec2<f32>(3.0, -1.0),
    vec2<f32>(-1.0, 3.0)
  );
  var out: VSOut;
  let p = pos[vid];
  out.pos = vec4<f32>(p, 0.0, 1.0);
  out.uv = vec2<f32>((p.x + 1.0) * 0.5, (1.0 - p.y) * 0.5);
  return out;
}

@group(0) @binding(0) var srcTex: texture_2d<f32>;
@group(0) @binding(1) var srcSamp: sampler;

@fragment
fn fs_main(@location(0) uv: vec2<f32>) -> @location(0) vec4<f32> {
  return textureSample(srcTex, srcSamp, uv);
}
`;

const PASSTHROUGH_WGSL = /* wgsl */ `
struct VSOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) uv: vec2<f32>,
};

@vertex
fn vs_main(@builtin(vertex_index) vid: u32) -> VSOut {
  var pos = array<vec2<f32>, 3>(
    vec2<f32>(-1.0, -1.0),
    vec2<f32>(3.0, -1.0),
    vec2<f32>(-1.0, 3.0)
  );
  var out: VSOut;
  let p = pos[vid];
  out.pos = vec4<f32>(p, 0.0, 1.0);
  out.uv = vec2<f32>((p.x + 1.0) * 0.5, (1.0 - p.y) * 0.5);
  return out;
}

@group(0) @binding(0) var texY: texture_2d<f32>;
@group(0) @binding(1) var texU: texture_2d<f32>;
@group(0) @binding(2) var texV: texture_2d<f32>;
@group(0) @binding(3) var linSamp: sampler;

@fragment
fn fs_main(@location(0) uv: vec2<f32>) -> @location(0) vec4<f32> {
  let y = (textureSample(texY, linSamp, uv).r - 16.0 / 255.0) * 1.164383;
  let u = textureSample(texU, linSamp, uv).r - 0.5;
  let v = textureSample(texV, linSamp, uv).r - 0.5;
  let r = y + 1.792741 * v;
  let g = y - 0.213249 * u - 0.532909 * v;
  let b = y + 2.112402 * u;
  return vec4<f32>(clamp(vec3<f32>(r, g, b), vec3<f32>(0.0), vec3<f32>(1.0)), 1.0);
}
`;

function packWeights(wObj) {
  const order = [
    ['c1_w', 200], ['c1_b', 8], ['p1_a', 8],
    ['c2_w', 32], ['c2_b', 4], ['p2_a', 4],
    ['c3_w', 144], ['c3_b', 4], ['p3_a', 4],
    ['c4_w', 32], ['c4_b', 8], ['p4_a', 8],
    ['c5_w', 288], ['c5_b', 4],
  ];
  const arr = new Float32Array(748);
  let off = 0;
  for (const [k, len] of order) {
    const src = wObj[k];
    if (!src || src.length !== len) {
      throw new Error(`Invalid weight ${k}: expected ${len}, got ${src && src.length}`);
    }
    arr.set(src, off);
    off += len;
  }
  return arr;
}

class WebGpuSrRenderer {
  constructor() {
    this.active = false;
    this.error = null;
    this.adapterInfo = null;
    this.isSwiftShader = false;
    this.use2dPresent = false;
    this.device = null;
    this.ctx = null;
    this.ctx2d = null;
    this.canvas = null;
    this.format = null;
    this.texW = 0;
    this.texH = 0;
    this.texCw = 0;
    this.texCh = 0;
    this.outW = 0;
    this.outH = 0;
    this._busy = false;
    this.gpuFrames = 0;
    this.gpuMsSum = 0;
    this.lastGpuMs = 0;
  }

  get avgGpuMs() {
    return this.gpuFrames > 0 ? this.gpuMsSum / this.gpuFrames : 0;
  }

  async init(canvas, weightsUrl = './weights/fsrcnn_s_2x.json') {
    try {
      if (!navigator.gpu) {
        throw new Error('navigator.gpu unavailable');
      }
      const adapter = await navigator.gpu.requestAdapter();
      if (!adapter) {
        throw new Error('WebGPU adapter unavailable');
      }
      const info = adapter.info || {};
      this.adapterInfo = {
        vendor: info.vendor || '',
        architecture: info.architecture || '',
        device: info.device || '',
        description: info.description || '',
      };
      this.isSwiftShader =
        this.adapterInfo.architecture.toLowerCase().includes('swiftshader') ||
        this.adapterInfo.description.toLowerCase().includes('swiftshader');
      const params = new URLSearchParams(window.location.search);
      const presentOverride = (params.get('sr_present') || '').toLowerCase();
      this.use2dPresent = presentOverride === '2d'
        ? true
        : (presentOverride === 'webgpu' ? false : this.isSwiftShader);

      const device = await adapter.requestDevice();
      const resp = await fetch(weightsUrl, { cache: 'no-store' });
      if (!resp.ok) {
        throw new Error(`Failed to load weights: ${resp.status}`);
      }
      const weightsJson = await resp.json();
      const weightsData = packWeights(weightsJson.weights);

      const format = navigator.gpu.getPreferredCanvasFormat();
      const s1Mod = device.createShaderModule({ code: STAGE1_WGSL });
      const s2Mod = device.createShaderModule({ code: STAGE2_WGSL });
      const s3Mod = device.createShaderModule({ code: STAGE3_WGSL });
      const blitMod = device.createShaderModule({ code: BLIT_WGSL });
      const passMod = device.createShaderModule({ code: PASSTHROUGH_WGSL });

      this.pStage1 = device.createComputePipeline({
        layout: 'auto',
        compute: { module: s1Mod, entryPoint: 'main' },
      });
      this.pStage2 = device.createComputePipeline({
        layout: 'auto',
        compute: { module: s2Mod, entryPoint: 'main' },
      });
      this.pStage3 = device.createComputePipeline({
        layout: 'auto',
        compute: { module: s3Mod, entryPoint: 'main' },
      });
      this.pBlit = device.createRenderPipeline({
        layout: 'auto',
        vertex: { module: blitMod, entryPoint: 'vs_main' },
        fragment: {
          module: blitMod,
          entryPoint: 'fs_main',
          targets: [{ format }],
        },
        primitive: { topology: 'triangle-list' },
      });
      this.pPassthrough = device.createRenderPipeline({
        layout: 'auto',
        vertex: { module: passMod, entryPoint: 'vs_main' },
        fragment: {
          module: passMod,
          entryPoint: 'fs_main',
          targets: [{ format }],
        },
        primitive: { topology: 'triangle-list' },
      });

      this.weightsBuf = device.createBuffer({
        size: weightsData.byteLength,
        usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST,
      });
      device.queue.writeBuffer(this.weightsBuf, 0, weightsData);

      this.paramsBuf = device.createBuffer({
        size: 16,
        usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST,
      });

      this.linSamp = device.createSampler({
        magFilter: 'linear',
        minFilter: 'linear',
        addressModeU: 'clamp-to-edge',
        addressModeV: 'clamp-to-edge',
      });

      this.device = device;
      this.canvas = canvas;
      this.format = format;

      if (this.use2dPresent) {
        const ctx2d = canvas.getContext('2d');
        if (!ctx2d) {
          throw new Error('canvas.getContext("2d") returned null');
        }
        this.ctx2d = ctx2d;
      } else {
        const ctx = canvas.getContext('webgpu');
        if (!ctx) {
          throw new Error('canvas.getContext("webgpu") returned null');
        }
        this.ctx = ctx;
        this.ctx.configure({
          device,
          format,
          alphaMode: 'opaque',
        });
      }

      this.active = true;
      this.error = null;
      return true;
    } catch (err) {
      this.active = false;
      this.error = String(err && err.message ? err.message : err);
      console.warn('[sr-webgpu] init failed, falling back to WebGL:', this.error);
      return false;
    }
  }

  _allocFrameResources(w, h, cw, ch, outW, outH) {
    if (this.texY) this.texY.destroy();
    if (this.texU) this.texU.destroy();
    if (this.texV) this.texV.destroy();
    if (this.outTex) this.outTex.destroy();
    if (this.feat4Buf) this.feat4Buf.destroy();
    if (this.feat8Buf) this.feat8Buf.destroy();
    if (this.readbackBuf) this.readbackBuf.destroy();

    const d = this.device;
    const texUsage = GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST;
    this.texY = d.createTexture({ size: [w, h], format: 'r8unorm', usage: texUsage });
    this.texU = d.createTexture({ size: [cw, ch], format: 'r8unorm', usage: texUsage });
    this.texV = d.createTexture({ size: [cw, ch], format: 'r8unorm', usage: texUsage });
    this.outTex = d.createTexture({
      size: [outW, outH],
      format: 'rgba8unorm',
      usage: GPUTextureUsage.STORAGE_BINDING | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC,
    });
    if (this.use2dPresent) {
      this.readbackBpr = Math.ceil((outW * 4) / 256) * 256;
      this.readbackBuf = d.createBuffer({
        size: this.readbackBpr * outH,
        usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ,
      });
    } else {
      this.readbackBpr = 0;
      this.readbackBuf = null;
    }

    const nPix = w * h;
    this.feat4Buf = d.createBuffer({
      size: nPix * 16,
      usage: GPUBufferUsage.STORAGE,
    });
    this.feat8Buf = d.createBuffer({
      size: nPix * 32,
      usage: GPUBufferUsage.STORAGE,
    });

    d.queue.writeBuffer(this.paramsBuf, 0, new Uint32Array([w, h, outW, outH]));

    this.bgStage1 = d.createBindGroup({
      layout: this.pStage1.getBindGroupLayout(0),
      entries: [
        { binding: 0, resource: { buffer: this.paramsBuf } },
        { binding: 1, resource: { buffer: this.weightsBuf } },
        { binding: 2, resource: this.texY.createView() },
        { binding: 3, resource: { buffer: this.feat4Buf } },
      ],
    });
    this.bgStage2 = d.createBindGroup({
      layout: this.pStage2.getBindGroupLayout(0),
      entries: [
        { binding: 0, resource: { buffer: this.paramsBuf } },
        { binding: 1, resource: { buffer: this.weightsBuf } },
        { binding: 2, resource: { buffer: this.feat4Buf } },
        { binding: 3, resource: { buffer: this.feat8Buf } },
      ],
    });
    this.bgStage3 = d.createBindGroup({
      layout: this.pStage3.getBindGroupLayout(0),
      entries: [
        { binding: 0, resource: { buffer: this.paramsBuf } },
        { binding: 1, resource: { buffer: this.weightsBuf } },
        { binding: 2, resource: { buffer: this.feat8Buf } },
        { binding: 3, resource: this.texY.createView() },
        { binding: 4, resource: this.texU.createView() },
        { binding: 5, resource: this.texV.createView() },
        { binding: 6, resource: this.linSamp },
        { binding: 7, resource: this.outTex.createView() },
      ],
    });
    this.bgBlit = d.createBindGroup({
      layout: this.pBlit.getBindGroupLayout(0),
      entries: [
        { binding: 0, resource: this.outTex.createView() },
        { binding: 1, resource: this.linSamp },
      ],
    });
    this.bgPassthrough = d.createBindGroup({
      layout: this.pPassthrough.getBindGroupLayout(0),
      entries: [
        { binding: 0, resource: this.texY.createView() },
        { binding: 1, resource: this.texU.createView() },
        { binding: 2, resource: this.texV.createView() },
        { binding: 3, resource: this.linSamp },
      ],
    });

    this.texW = w;
    this.texH = h;
    this.texCw = cw;
    this.texCh = ch;
    this.outW = outW;
    this.outH = outH;
  }

  draw(w, h, cw, ch, yData, uData, vData, maxOutW, maxOutH) {
    if (!this.active) return;
    if (this.use2dPresent && this._busy) return;
    const useSr = w <= 720 && h <= 540;
    let outW = useSr ? w * 2 : w;
    let outH = useSr ? h * 2 : h;
    if (!useSr && maxOutW > 0 && maxOutH > 0) {
      outW = Math.min(outW, maxOutW);
      outH = Math.min(outH, maxOutH);
    }

    if (
      w !== this.texW || h !== this.texH ||
      cw !== this.texCw || ch !== this.texCh ||
      outW !== this.outW || outH !== this.outH
    ) {
      this._allocFrameResources(w, h, cw, ch, outW, outH);
    }

    if (this.canvas.width !== outW || this.canvas.height !== outH) {
      this.canvas.width = outW;
      this.canvas.height = outH;
    }

    const t0 = performance.now();
    const q = this.device.queue;
    q.writeTexture({ texture: this.texY }, yData, { bytesPerRow: w }, { width: w, height: h });
    q.writeTexture({ texture: this.texU }, uData, { bytesPerRow: cw }, { width: cw, height: ch });
    q.writeTexture({ texture: this.texV }, vData, { bytesPerRow: cw }, { width: cw, height: ch });

    const enc = this.device.createCommandEncoder();
    if (useSr) {
      const wgX = Math.ceil(w / 16);
      const wgY = Math.ceil(h / 16);
      const p1 = enc.beginComputePass();
      p1.setPipeline(this.pStage1);
      p1.setBindGroup(0, this.bgStage1);
      p1.dispatchWorkgroups(wgX, wgY);
      p1.end();

      const p2 = enc.beginComputePass();
      p2.setPipeline(this.pStage2);
      p2.setBindGroup(0, this.bgStage2);
      p2.dispatchWorkgroups(wgX, wgY);
      p2.end();

      const p3 = enc.beginComputePass();
      p3.setPipeline(this.pStage3);
      p3.setBindGroup(0, this.bgStage3);
      p3.dispatchWorkgroups(wgX, wgY);
      p3.end();

      if (this.use2dPresent) {
        enc.copyTextureToBuffer(
          { texture: this.outTex },
          { buffer: this.readbackBuf, bytesPerRow: this.readbackBpr },
          { width: outW, height: outH }
        );
      } else {
        const rp = enc.beginRenderPass({
          colorAttachments: [{
            view: this.ctx.getCurrentTexture().createView(),
            loadOp: 'clear',
            storeOp: 'store',
            clearValue: { r: 0, g: 0, b: 0, a: 1 },
          }],
        });
        rp.setPipeline(this.pBlit);
        rp.setBindGroup(0, this.bgBlit);
        rp.draw(3);
        rp.end();
      }
    } else if (!this.use2dPresent) {
      const rp = enc.beginRenderPass({
        colorAttachments: [{
          view: this.ctx.getCurrentTexture().createView(),
          loadOp: 'clear',
          storeOp: 'store',
          clearValue: { r: 0, g: 0, b: 0, a: 1 },
        }],
      });
      rp.setPipeline(this.pPassthrough);
      rp.setBindGroup(0, this.bgPassthrough);
      rp.draw(3);
      rp.end();
    }

    q.submit([enc.finish()]);

    if (this.use2dPresent && useSr) {
      this._busy = true;
      const rb = this.readbackBuf;
      const bpr = this.readbackBpr;
      const ctx2d = this.ctx2d;
      rb.mapAsync(GPUMapMode.READ).then(() => {
        try {
          const mapped = new Uint8Array(rb.getMappedRange());
          const rowBytes = outW * 4;
          const pixels = new Uint8ClampedArray(rowBytes * outH);
          if (bpr === rowBytes) {
            pixels.set(mapped);
          } else {
            for (let row = 0; row < outH; row++) {
              pixels.set(mapped.subarray(row * bpr, row * bpr + rowBytes), row * rowBytes);
            }
          }
          ctx2d.putImageData(new ImageData(pixels, outW, outH), 0, 0);
        } finally {
          rb.unmap();
          const dt = performance.now() - t0;
          this.lastGpuMs = dt;
          this.gpuMsSum += dt;
          this.gpuFrames += 1;
          this._busy = false;
        }
      }).catch(() => {
        this._busy = false;
      });
    } else {
      q.onSubmittedWorkDone().then(() => {
        const dt = performance.now() - t0;
        this.lastGpuMs = dt;
        this.gpuMsSum += dt;
        this.gpuFrames += 1;
      });
    }
  }
}

window.__srWebGpu = new WebGpuSrRenderer();
window.__initWebGpuSr = async function initWebGpuSr(canvas) {
  return window.__srWebGpu.init(canvas);
};
