// GPU side of umber's WebGPU backend (src/webgpu.c), imported by wasm as `umber_webgpu`.
// Lifecycle, error scopes, lenses and canvas presentation are documented in DEVELOPMENT.md.

// Matches src/webgpu.c _Static_asserts; verified by scripts/check-style.py.
const LAYOUT = Object.freeze({
  ATLAS_SIDE: 2048,
  PAGE: 16,
  NO_SLOT: 0xffffffff,
  UNIFORM_STRIDE: 256,
  FRAME_UNIFORM_BYTES: 224,
  UNIFORM_EXTENTS: 96,
  INSTANCE_BYTES: 160,
  MATERIAL_BYTES: 192,
  STUDIO_BYTES: 256,
  PIPE_MATERIAL_OPAQUE: 6,
  PIPE_MATERIAL_GLASS: 7,
  PIPE_MATERIAL_GLOW: 8,
  DRAW_BYTES: 76,
  DRAW_COUNT: 4,
  DRAW_PIPE: 8,
  DRAW_PAGES: 12,
  LENS_BASE: 2049,
  MAX_LENSES: 64,
  TAKE_STEP: 0x80000000,
  COMPOSE_STEP: 0x40000000,
  TAKE_BYTES: 32,
  TAKE_LENS: 0,
  TAKE_WIDTH: 4,
  TAKE_HEIGHT: 8,
  TAKE_UNIFORM: 12,
  TAKE_ELEMENT: 16,
  TAKE_FLAGS: 20,
  TAKE_RIM_WIDTH: 24,
  TAKE_RIM_HEIGHT: 28,
  PASS_BYTES: 32,
  ARGS_TARGET: 0,
  ARGS_WIDTH: 4,
  ARGS_HEIGHT: 8,
  ARGS_INSTANCES: 12,
  ARGS_INSTANCE_COUNT: 16,
  ARGS_DRAWS: 20,
  ARGS_UNIFORMS: 24,
  ARGS_DRAW_COUNT: 28,
  ARGS_CLEAR: 32,
  ARGS_ATLAS: 48,
  ARGS_DIRTY: 52,
  ARGS_CAPTURE: 68,
  ARGS_FRAME: 72,
  ARGS_SPANS_MS: 80,
  ARGS_STEPS: 104,
  ARGS_STEP_COUNT: 108,
  ARGS_TAKES: 112,
  ARGS_TAKE_COUNT: 116,
  ARGS_RECORD_PASSES: 120,
  ARGS_MATERIALS: 124,
  ARGS_MATERIAL_COUNT: 128,
  ARGS_STUDIO: 132,
  ARGS_HAS_MATERIALS: 136,
  ARGS_DIRTY_RECTS: 140,
  ARGS_DIRTY_COUNT: 144,
  ARGS_COMPOSE_STEPS: 148,
  ARGS_COMPOSE_AREAS: 152,
  ARGS_SCRATCH_CLEAR: 156,
});

const LENS_FORMAT = "rgba16float";
const TAKE_COPY_ONLY = 1;
const TAKE_SEPARABLE = 2;
const TAKE_HAS_RIM = 4;
const TAKE_RIM_SEPARABLE = 8;
const TAKE_SCRATCH = 16;
const RIM_BASE = LAYOUT.LENS_BASE + LAYOUT.MAX_LENSES;
const QUERIES = 2 * (4 * LAYOUT.MAX_LENSES + 1);

/** Requests a WebGPU adapter and device, enabling timestamp-query when available. */
export async function umberDevice(gpu = navigator.gpu, options = {}) {
  const adapter = await gpu.requestAdapter(options);
  if (adapter === null) throw new Error("the browser offers no WebGPU adapter");
  const timestamps = adapter.features.has("timestamp-query");
  const device = await adapter.requestDevice({ requiredFeatures: timestamps ? ["timestamp-query"] : [] });
  return { adapter, device, timestamps, adapterInfo: adapter.info };
}

export class UmberWebGPU {
  /** Compiles shapes.wgsl and optional lens.wgsl pipelines on DEVICE. */
  static async create(device, shapes, { adapterInfo = null, timestamps = false, lens = null } = {}) {
    const gpu = new UmberWebGPU(device, adapterInfo, timestamps);
    await gpu.makePipelines(shapes);
    await gpu.makeLensPipelines(lens);
    return gpu;
  }

  constructor(device, adapterInfo, timestamps) {
    this.device = device;
    this.adapterInfo = adapterInfo;
    this.timestamps = timestamps;
    this.errors = [];
    this.memory = null;
    this.opened = null;
    this.declined = null;
    this.blurDeclined = null;
    this.onError = (e) => this.fail(`the device: ${e.error.message}`);
    this.canvases = [null];
    this.onFailure = null;
    this.forget();
  }

  forget() {
    this.lastError = "";
    this.failure = null;
    this.lostReason = null;
    this.textures = new Map();
    this.targets = new Map();
    this.lenses = [];
    this.rimLenses = [];
    this.downMid = null;
    this.pages = new Map();
    this.frames = new Map();
    this.times = new Map();
    this.stamps = new Set();
    this.pending = new Set();
    this.bufferBytes = 0;
    this.instances = null;
    this.uniforms = null;
    this.uniformScratch = null;
    this.materials = null;
    this.studio = null;
    this.frameGroup = null;
    this.materialGroup = null;
    this.blank = null;
    this.blankView = null;
    this.querySet = null;
    this.resolved = null;
  }

  async makePipelines(shapes) {
    const d = this.device;
    const module = d.createShaderModule({ code: shapes });
    const info = await module.getCompilationInfo();
    const wrong = info.messages.filter((m) => m.type === "error");
    if (wrong.length > 0) {
      throw new Error(`shapes.wgsl: ${wrong.map((m) => `${m.lineNum}:${m.linePos} ${m.message}`).join("; ")}`);
    }
    const both = GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT;
    this.frameLayout = d.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: both, buffer: { type: "read-only-storage" } },
        { binding: 1, visibility: GPUShaderStage.FRAGMENT, sampler: { type: "filtering" } },
        { binding: 2, visibility: both, buffer: { type: "uniform", hasDynamicOffset: true, minBindingSize: LAYOUT.FRAME_UNIFORM_BYTES } },
      ],
    });
    this.pageLayout = d.createBindGroupLayout({
      entries: Array.from({ length: LAYOUT.PAGE }, (_, k) => ({
        binding: k,
        visibility: GPUShaderStage.FRAGMENT,
        texture: { sampleType: "float" },
      })),
    });
    this.emptyLayout = d.createBindGroupLayout({ entries: [] });
    this.emptyGroup = d.createBindGroup({ layout: this.emptyLayout, entries: [] });
    this.materialLayout = d.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: GPUShaderStage.FRAGMENT, buffer: { type: "read-only-storage" } },
        { binding: 1, visibility: GPUShaderStage.FRAGMENT, buffer: { type: "uniform", minBindingSize: LAYOUT.STUDIO_BYTES } },
      ],
    });
    const untexturedLayout = d.createPipelineLayout({ bindGroupLayouts: [this.frameLayout] });
    const texturedLayout = d.createPipelineLayout({ bindGroupLayouts: [this.frameLayout, this.pageLayout] });
    const matOpaqueLayout = d.createPipelineLayout({
      bindGroupLayouts: [this.frameLayout, this.emptyLayout, this.materialLayout],
    });
    const matGlassLayout = d.createPipelineLayout({
      bindGroupLayouts: [this.frameLayout, this.pageLayout, this.materialLayout],
    });
    const blend = (src, dst = "one-minus-src-alpha") => ({
      color: { srcFactor: src, dstFactor: dst, operation: "add" },
      alpha: { srcFactor: src, dstFactor: dst, operation: "add" },
    });
    const pipeline = (layout, entryPoint, src, dst) => d.createRenderPipelineAsync({
      layout,
      vertex: { module, entryPoint: "vertex_main" },
      fragment: { module, entryPoint, targets: [{ format: "rgba8unorm", blend: blend(src, dst) }] },
      primitive: { topology: "triangle-list" },
    });
    const [flat, solid, textured, lens, punch, matOpaque, matGlassPunch, matGlass, matGlow] = await Promise.all([
      pipeline(untexturedLayout, "flat_main", "one"),
      pipeline(untexturedLayout, "solid_main", "one"),
      pipeline(texturedLayout, "textured_main", "one"),
      pipeline(texturedLayout, "lens_main", "one"),
      pipeline(untexturedLayout, "flat_main", "zero"),
      pipeline(matOpaqueLayout, "material_opaque_main", "one"),
      pipeline(matGlassLayout, "material_glass_punch_main", "zero", "one-minus-src-alpha"),
      pipeline(matGlassLayout, "material_glass_main", "one", "one"),
      pipeline(matOpaqueLayout, "material_glow_main", "one", "one"),
    ]);
    this.materialGlassPunch = matGlassPunch;
    this.pipelines = [flat, solid, textured, lens, punch, flat, matOpaque, matGlass, matGlow];
    this.sampler = d.createSampler({
      magFilter: "linear",
      minFilter: "linear",
      addressModeU: "clamp-to-edge",
      addressModeV: "clamp-to-edge",
    });
  }

  async makeLensPipelines(lens) {
    this.declined = null;
    this.blurDeclined = null;
    this.down = undefined;
    this.blur = undefined;
    if (lens === null || lens === undefined) {
      this.declined = "no lens shader was given (umber's shaders/wgsl/lens.wgsl)";
      return;
    }
    const d = this.device;
    let module = null;
    let layout = null;
    const pipeline = (entryPoint) => d.createRenderPipelineAsync({
      layout,
      vertex: { module, entryPoint: "cover_main" },
      fragment: { module, entryPoint, targets: [{ format: LENS_FORMAT }] },
      primitive: { topology: "triangle-list" },
    });
    d.pushErrorScope("validation");
    try {
      module = d.createShaderModule({ code: lens });
      const info = await module.getCompilationInfo();
      const wrong = info.messages.filter((m) => m.type === "error");
      if (wrong.length > 0) {
        throw new Error(`lens.wgsl: ${wrong.map((m) => `${m.lineNum}:${m.linePos} ${m.message}`).join("; ")}`);
      }
      d.createTexture({
        size: [1, 1],
        format: LENS_FORMAT,
        usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING,
      }).destroy();
      this.lensLayout = d.createBindGroupLayout({
        entries: [
          { binding: 0, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: "float" } },
          { binding: 1, visibility: GPUShaderStage.FRAGMENT, sampler: { type: "filtering" } },
          {
            binding: 2,
            visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT,
            buffer: { type: "uniform", hasDynamicOffset: true, minBindingSize: LAYOUT.PASS_BYTES },
          },
        ],
      });
      layout = d.createPipelineLayout({ bindGroupLayouts: [this.lensLayout] });
      this.down = await pipeline("down_main");
    } catch (e) {
      this.declined = `the lens passes cannot be made on this device: ${e?.message ?? e}`;
    } finally {
      const e = await d.popErrorScope();
      if (e !== null && this.declined === null) {
        this.declined = `the lens passes cannot be made on this device: ${e.message}`;
      }
    }
    if (this.declined !== null) {
      this.down = undefined;
      return;
    }
    d.pushErrorScope("validation");
    try {
      this.blur = await pipeline("blur_main");
    } catch (e) {
      this.blurDeclined = `the lens blur pass cannot be made on this device: ${e?.message ?? e}`;
    } finally {
      const e = await d.popErrorScope();
      if (e !== null && this.blurDeclined === null) {
        this.blurDeclined = `the lens blur pass cannot be made on this device: ${e.message}`;
      }
    }
    if (this.blurDeclined !== null) {
      this.blur = undefined;
    }
  }

  /** Configures CANVAS for WebGPU presentation and returns its handle for umber_webgpu_canvas_target. */
  canvas(canvas, { alphaMode = "opaque" } = {}) {
    const context = canvas.getContext("webgpu");
    if (context === null) throw new Error("the canvas has no WebGPU context: it holds another kind already");
    context.configure({
      device: this.device,
      format: "rgba8unorm",
      alphaMode,
      usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_DST,
    });
    return this.canvases.push(context) - 1;
  }

  /** Binds the wasm instance memory used by umber_webgpu imports. */
  bind(instance) { this.memory = instance.exports.memory; }

  /** Resolves once pending readbacks, timestamps and error scopes finish; rejects on held errors. */
  async settle() {
    if (this.opened !== null && this.lostReason === null) {
      await this.device.queue.onSubmittedWorkDone().catch(() => {});
    }
    while (this.pending.size > 0) await Promise.all([...this.pending]);
    const held = this.held();
    if (held !== null) throw new Error(held);
  }

  held() { return this.lostReason !== null ? `the device was lost (${this.lostReason})` : this.failure; }

  fail(reason) {
    this.errors.push(reason);
    const first = this.held() === null;
    this.failure ??= reason;
    if (first) this.onFailure?.(this.held());
  }

  track(promise) {
    const tracked = promise.finally(() => this.pending.delete(tracked));
    this.pending.add(tracked);
  }

  scoped(what, f) {
    const d = this.device;
    d.pushErrorScope("internal");
    d.pushErrorScope("out-of-memory");
    d.pushErrorScope("validation");
    try {
      return f();
    } finally {
      const token = this.opened;
      this.track(Promise.all([d.popErrorScope(), d.popErrorScope(), d.popErrorScope()]).then((found) => {
        for (const e of found) {
          if (e !== null && this.opened === token) this.fail(`${what}: ${e.message}`);
        }
      }, () => {}));
    }
  }

  view() { return new DataView(this.memory.buffer); }

  write(at, size, text) {
    const bytes = new TextEncoder().encode(text).subarray(0, Math.max(0, size - 1));
    new Uint8Array(this.memory.buffer).set([...bytes, 0], at);
  }

  failed(why) {
    this.lastError = why;
    return 0;
  }

  tooLarge(w, h) {
    const most = this.device.limits.maxTextureDimension2D;
    if (w >= 1 && h >= 1 && w <= most && h <= most) return null;
    return `${w}x${h} pixels is past the device's textures, 1 to ${most} pixels a side`;
  }

  acquire() {
    const d = this.device;
    const token = {};
    this.forget();
    this.opened = token;
    d.addEventListener("uncapturederror", this.onError);
    const self = new WeakRef(this);
    d.lost.then((info) => {
      const g = self.deref();
      if (g === undefined || g.opened !== token) return;
      const first = g.held() === null;
      g.lostReason = `${info.reason}: ${info.message}`;
      if (first) g.onFailure?.(g.held());
    });
    this.scoped("opening", () => {
      this.blank = d.createTexture({ size: [1, 1], format: "rgba8unorm", usage: GPUTextureUsage.TEXTURE_BINDING });
      this.blankView = this.blank.createView();
      const side = LAYOUT.ATLAS_SIDE;
      const atlas = d.createTexture({
        size: [side, side],
        format: "r8unorm",
        usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
      });
      this.textures.set(0, { texture: atlas, view: atlas.createView(), bytes: side * side });
      if (this.timestamps) {
        this.querySet = d.createQuerySet({ type: "timestamp", count: QUERIES });
        this.resolved = d.createBuffer({
          size: QUERIES * 8,
          usage: GPUBufferUsage.QUERY_RESOLVE | GPUBufferUsage.COPY_SRC,
        });
      }
    });
  }

  release() {
    this.device.removeEventListener("uncapturederror", this.onError);
    this.opened = null;
    for (const t of this.textures.values()) t.texture.destroy();
    for (const t of this.targets.values()) {
      t.texture.destroy();
      t.scratch?.destroy();
      this.drop(t.readback);
    }
    for (const l of this.lenses) {
      l?.low?.destroy();
      l?.other?.destroy();
    }
    for (const l of this.rimLenses) {
      l?.low?.destroy();
      l?.other?.destroy();
    }
    this.downMid?.texture.destroy();
    this.blank?.destroy();
    this.instances?.destroy();
    this.uniforms?.destroy();
    this.materials?.destroy();
    this.studio?.destroy();
    this.querySet?.destroy();
    this.resolved?.destroy();
    for (const b of this.stamps) b.destroy();
    this.forget();
  }

  drop(readback) {
    if (readback === null || readback.dropped) return;
    readback.dropped = true;
    readback.buffer.destroy();
  }

  page(slots) {
    const key = slots.join(",");
    let entry = this.pages.get(key);
    if (entry === undefined) {
      const group = this.device.createBindGroup({
        layout: this.pageLayout,
        entries: slots.map((slot, k) => ({ binding: k, resource: this.viewOf(slot) })),
      });
      entry = { slots: slots.slice(), group };
      this.pages.set(key, entry);
    }
    return entry.group;
  }

  invalidatePages(slot) {
    for (const [key, entry] of this.pages) {
      if (entry.slots.includes(slot)) this.pages.delete(key);
    }
  }

  viewOf(slot) {
    if (slot === LAYOUT.NO_SLOT) return this.blankView;
    if (slot >= RIM_BASE) return this.rimLenses[slot - RIM_BASE]?.lowView ?? this.blankView;
    if (slot >= LAYOUT.LENS_BASE) return this.lenses[slot - LAYOUT.LENS_BASE]?.lowView ?? this.blankView;
    return this.textures.get(slot)?.view ?? this.blankView;
  }

  lensBucket(n) {
    const maxSide = this.device.limits.maxTextureDimension2D;
    const step = n <= 256 ? 64 : n <= 1024 ? 128 : 256;
    return Math.min(maxSide, Math.max(64, Math.ceil(n / step) * step));
  }

  fitLensPool(pool, slotBase, l, w, h, copyOnly) {
    const held = pool[l];
    const wantW = this.lensBucket(w);
    const wantH = this.lensBucket(h);
    const make = (aw, ah) => this.device.createTexture({
      size: [aw, ah],
      format: LENS_FORMAT,
      usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING,
    });
    if (
      held !== undefined &&
      w <= held.allocW &&
      h <= held.allocH &&
      held.allocW <= 2 * wantW &&
      held.allocH <= 2 * wantH
    ) {
      held.w = w;
      held.h = h;
      if (copyOnly) {
        if (held.other !== null) {
          held.other.destroy();
          held.other = null;
          held.otherView = null;
        }
        return held;
      }
      if (held.other !== null) return held;
      held.other = make(held.allocW, held.allocH);
      held.otherView = held.other.createView();
      return held;
    }
    held?.low?.destroy();
    held?.other?.destroy();
    const low = make(wantW, wantH);
    const other = copyOnly ? null : make(wantW, wantH);
    pool[l] = {
      low,
      other,
      lowView: low.createView(),
      otherView: other ? other.createView() : null,
      w,
      h,
      allocW: wantW,
      allocH: wantH,
    };
    this.invalidatePages(slotBase + l);
    return pool[l];
  }

  fitLens(l, w, h, copyOnly) {
    return this.fitLensPool(this.lenses, LAYOUT.LENS_BASE, l, w, h, copyOnly);
  }

  fitRimLens(l, w, h) {
    return this.fitLensPool(this.rimLenses, RIM_BASE, l, w, h, false);
  }

  dropRimLens(l) {
    const held = this.rimLenses[l];
    if (held === undefined) return;
    held.low?.destroy();
    held.other?.destroy();
    this.rimLenses[l] = undefined;
    this.invalidatePages(RIM_BASE + l);
  }

  fitDownMid(w, h) {
    const held = this.downMid;
    const wantW = this.lensBucket(w);
    const wantH = this.lensBucket(h);
    if (
      held !== null &&
      w <= held.allocW &&
      h <= held.allocH &&
      held.allocW <= 2 * wantW &&
      held.allocH <= 2 * wantH
    ) {
      return held;
    }
    held?.texture.destroy();
    const texture = this.device.createTexture({
      size: [wantW, wantH],
      format: LENS_FORMAT,
      usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING,
    });
    this.downMid = { texture, view: texture.createView(), allocW: wantW, allocH: wantH };
    return this.downMid;
  }

  fit(field, bytes, usage) {
    const held = this[field];
    if (held !== null && held.size >= bytes) return false;
    if (held !== null) {
      this.bufferBytes -= held.size;
      held.destroy();
    }
    const size = Math.max(4096, 2 ** Math.ceil(Math.log2(bytes)));
    this[field] = this.device.createBuffer({ size, usage: usage | GPUBufferUsage.COPY_DST });
    this.bufferBytes += size;
    return true;
  }

  openImport(why, whySize, described, describedSize) {
    const info = this.adapterInfo ?? {};
    const name = [info.vendor, info.architecture, info.device, info.description].filter((s) => s).join(" ") || "unnamed";
    const lensMode = this.declined !== null ? "fallback" : this.blurDeclined !== null ? "clear" : "glass";
    this.write(
      described,
      describedSize,
      `adapter=${name.replaceAll(" ", "/")} fallback=${info.isFallbackAdapter ? "yes" : "no"} timestamps=${this.timestamps ? "on" : "none"} lenses=${lensMode}`,
    );
    const refused = this.pipelines === undefined
      ? "UmberWebGPU.create was not awaited before the backend opened"
      : this.opened !== null
        ? "this module's WebGPU side serves an open backend already; close it first"
        : null;
    if (refused !== null) {
      this.write(why, whySize, refused);
      return 0;
    }
    this.acquire();
    return 1;
  }

  textureImport(slot, w, h, rgba) {
    const too = this.tooLarge(w, h);
    if (too !== null) return this.failed(too);
    try {
      return this.scoped(`image ${slot}`, () => {
        const held = this.textures.get(slot);
        let texture = held !== undefined && held.w === w && held.h === h ? held.texture : null;
        let view = texture !== null ? held.view : null;
        if (texture === null) {
          held?.texture.destroy();
          texture = this.device.createTexture({
            size: [w, h],
            format: "rgba8unorm",
            usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
          });
          view = texture.createView();
          this.textures.set(slot, { texture, view, bytes: w * h * 4, w, h });
          this.invalidatePages(slot);
        }
        this.device.queue.writeTexture(
          { texture },
          this.memory.buffer,
          { offset: rgba, bytesPerRow: w * 4, rowsPerImage: h },
          [w, h],
        );
        return 1;
      });
    } catch (e) {
      return this.failed(String(e));
    }
  }

  textureSubrectImport(slot, x, y, w, h, rgba) {
    const held = this.textures.get(slot);
    if (held === undefined || x < 0 || y < 0 || w < 1 || h < 1 || x + w > held.w || y + h > held.h) {
      return this.failed(`image ${slot}: subrect out of bounds`);
    }
    try {
      return this.scoped(`image ${slot} subrect`, () => {
        this.device.queue.writeTexture(
          { texture: held.texture, origin: [x, y, 0] },
          this.memory.buffer,
          { offset: rgba, bytesPerRow: w * 4, rowsPerImage: h },
          [w, h],
        );
        return 1;
      });
    } catch (e) {
      return this.failed(String(e));
    }
  }

  targetImport(id, w, h) {
    const too = this.tooLarge(w, h);
    if (too !== null) return this.failed(too);
    try {
      return this.scoped(`target ${id}`, () => {
        const held = this.targets.get(id);
        held?.texture.destroy();
        held?.scratch?.destroy();
        const texture = this.device.createTexture({
          size: [w, h],
          format: "rgba8unorm",
          usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC | GPUTextureUsage.TEXTURE_BINDING,
        });
        this.targets.set(id, {
          texture,
          view: texture.createView(),
          scratch: null,
          scratchView: null,
          w,
          h,
          readback: held?.readback ?? null,
          canvas: held?.canvas ?? null,
        });
        return 1;
      });
    } catch (e) {
      return this.failed(String(e));
    }
  }

  readImport(id, rgba, capacity) {
    const r = this.targets.get(id)?.readback;
    if (!r) return this.failed("no frame drawn into the target was captured");
    if (r.failure !== null) return this.failed(r.failure);
    const held = this.held();
    if (held !== null) return this.failed(held);
    if (r.pixels === null) {
      return this.failed("the captured frame's pixels have not come back yet; settle() resolves once they have");
    }
    if (r.pixels.length > capacity) return this.failed("the captured frame does not fit");
    new Uint8Array(this.memory.buffer).set(r.pixels, rgba);
    return 1;
  }

  cacheId() {
    const info = this.adapterInfo ?? {};
    const lensMode = this.declined !== null ? "nolens" : this.blurDeclined !== null ? "noblur" : "lens";
    const maxSide = Math.max(0, Math.min(Number(this.device.limits?.maxTextureDimension2D) || 0, 0x7fffffff));
    const fields = [
      String(info.vendor ?? ""),
      String(info.architecture ?? ""),
      String(info.device ?? ""),
      String(info.description ?? ""),
      info.isFallbackAdapter ? "1" : "0",
      lensMode,
      String(maxSide),
    ];
    const enc = new TextEncoder();
    const MASK = (1n << 64n) - 1n;
    let h1 = 0xcbf29ce484222325n;
    let h2 = 0x100000001b3n ^ 0x9e3779b97f4a7c15n;
    const feed = (bytes) => {
      for (const b of bytes) {
        const v = BigInt(b);
        h1 = ((h1 ^ v) * 0x100000001b3n) & MASK;
        h2 = ((h2 ^ (v + 0x9dn)) * 0x100000001b3n) & MASK;
      }
    };
    for (const field of fields) {
      const bytes = enc.encode(field);
      feed(enc.encode(`${bytes.length}:`));
      feed(bytes);
      feed([0]);
    }
    const digest = `${h1.toString(16).padStart(16, "0")}${h2.toString(16).padStart(16, "0")}`;
    return `wgpu1:${lensMode}:${digest}`;
  }

  frameStatusImport(frame) {
    const entry = this.frames.get(frame);
    if (entry === undefined) return -1;
    return entry.done ? 1 : 0;
  }

  timesImport(frame, passes, capacity) {
    const t = this.times.get(frame);
    if (t === undefined) return 0;
    const v = this.view();
    const n = Math.min(capacity, t.length);
    for (let k = 0; k < n; k++) {
      v.setFloat64(passes + 24 * k, t[k][0], true);
      v.setFloat64(passes + 24 * k + 8, t[k][1], true);
      v.setFloat64(passes + 24 * k + 16, t[k][2], true);
    }
    return n;
  }

  memoryImport() {
    const tex = [...this.textures.values()].reduce((n, t) => n + t.bytes, 0);
    const tgt = [...this.targets.values()].reduce((n, t) => n + t.w * t.h * 4 * (t.scratch !== null ? 2 : 1), 0);
    const poolBytes = (pool) => pool.reduce(
      (n, l) => n + (l ? (l.other !== null ? 2 : 1) * l.allocW * l.allocH * 8 : 0),
      0,
    );
    const lns = poolBytes(this.lenses) + poolBytes(this.rimLenses) +
      (this.downMid !== null ? this.downMid.allocW * this.downMid.allocH * 8 : 0);
    return tex + tgt + lns + this.bufferBytes;
  }

  imports() {
    const g = this;
    return {
      open: (why, whySize, described, describedSize) => g.openImport(why, whySize, described, describedSize),
      max_side: () => Math.max(0, Math.min(Number(g.device.limits?.maxTextureDimension2D) || 0, 0x7fffffff)),
      cache_id: (out, size) => g.write(out, size, g.cacheId()),
      lenses: (why, whySize) => {
        const side = Math.max(1, Math.min(g.device.limits.maxTextureDimension2D, 0x7fffffff));
        if (g.declined !== null) {
          g.write(why, whySize, g.declined);
          return 0;
        }
        if (g.blurDeclined !== null) {
          g.write(why, whySize, g.blurDeclined);
          return -side;
        }
        return side;
      },
      destroy: () => g.release(),
      texture: (slot, w, h, rgba) => g.textureImport(slot, w, h, rgba),
      texture_subrect: (slot, x, y, w, h, rgba) => g.textureSubrectImport(slot, x, y, w, h, rgba),
      drop: (slot) => {
        g.textures.get(slot)?.texture.destroy();
        g.textures.delete(slot);
        g.invalidatePages(slot);
      },
      target: (id, w, h) => g.targetImport(id, w, h),
      present: (id, canvas) => {
        const context = g.canvases[canvas];
        const t = g.targets.get(id);
        if (!context || t === undefined) return g.failed(`no canvas ${canvas} was given to canvas()`);
        t.canvas = context;
        return 1;
      },
      close_target: (id) => {
        const t = g.targets.get(id);
        if (t === undefined) return;
        t.texture.destroy();
        t.scratch?.destroy();
        g.drop(t.readback);
        g.targets.delete(id);
      },
      frame: (args) => {
        const held = g.held();
        if (held !== null) return g.failed(held);
        try {
          return g.scoped(`frame ${g.view().getFloat64(args + LAYOUT.ARGS_FRAME, true)}`, () => g.frame(args));
        } catch (e) {
          return g.failed(String(e));
        }
      },
      done: (id) => {
        const r = g.targets.get(id)?.readback;
        return r && (r.pixels !== null || r.failure !== null) ? 1 : 0;
      },
      read: (id, rgba, capacity) => g.readImport(id, rgba, capacity),
      times: (frame, passes, capacity) => g.timesImport(frame, passes, capacity),
      frame_status: (frame) => g.frameStatusImport(frame),
      failure: (out, size) => {
        const held = g.held();
        if (held === null) return 0;
        g.write(out, size, held);
        return 1;
      },
      lost: () => (g.lostReason !== null ? 1 : 0),
      memory: () => g.memoryImport(),
      error: (out, size) => g.write(out, size, g.lastError),
    };
  }

  decodeFrame(args) {
    const v = this.view();
    const u32 = (at) => v.getUint32(args + at, true);
    const f32 = (at) => v.getFloat32(args + at, true);
    const i32 = (at) => v.getInt32(args + at, true);
    return {
      id: u32(LAYOUT.ARGS_TARGET),
      width: u32(LAYOUT.ARGS_WIDTH),
      height: u32(LAYOUT.ARGS_HEIGHT),
      instances: u32(LAYOUT.ARGS_INSTANCES),
      instanceCount: u32(LAYOUT.ARGS_INSTANCE_COUNT),
      draws: u32(LAYOUT.ARGS_DRAWS),
      uniforms: u32(LAYOUT.ARGS_UNIFORMS),
      drawCount: u32(LAYOUT.ARGS_DRAW_COUNT),
      clear: {
        r: f32(LAYOUT.ARGS_CLEAR),
        g: f32(LAYOUT.ARGS_CLEAR + 4),
        b: f32(LAYOUT.ARGS_CLEAR + 8),
        a: f32(LAYOUT.ARGS_CLEAR + 12),
      },
      atlas: u32(LAYOUT.ARGS_ATLAS),
      dirty: [
        i32(LAYOUT.ARGS_DIRTY),
        i32(LAYOUT.ARGS_DIRTY + 4),
        i32(LAYOUT.ARGS_DIRTY + 8),
        i32(LAYOUT.ARGS_DIRTY + 12),
      ],
      capture: u32(LAYOUT.ARGS_CAPTURE) !== 0,
      frame: v.getFloat64(args + LAYOUT.ARGS_FRAME, true),
      steps: u32(LAYOUT.ARGS_STEPS),
      stepCount: u32(LAYOUT.ARGS_STEP_COUNT),
      takes: u32(LAYOUT.ARGS_TAKES),
      takeCount: u32(LAYOUT.ARGS_TAKE_COUNT),
      recordPasses: u32(LAYOUT.ARGS_RECORD_PASSES) !== 0,
      materials: u32(LAYOUT.ARGS_MATERIALS),
      materialCount: u32(LAYOUT.ARGS_MATERIAL_COUNT),
      studio: u32(LAYOUT.ARGS_STUDIO),
      hasMaterials: u32(LAYOUT.ARGS_HAS_MATERIALS) !== 0,
      dirtyRects: u32(LAYOUT.ARGS_DIRTY_RECTS),
      dirtyCount: u32(LAYOUT.ARGS_DIRTY_COUNT),
      composeSteps: u32(LAYOUT.ARGS_COMPOSE_STEPS),
      composeAreas: u32(LAYOUT.ARGS_COMPOSE_AREAS),
      scratchClear: {
        r: f32(LAYOUT.ARGS_SCRATCH_CLEAR),
        g: f32(LAYOUT.ARGS_SCRATCH_CLEAR + 4),
        b: f32(LAYOUT.ARGS_SCRATCH_CLEAR + 8),
        a: f32(LAYOUT.ARGS_SCRATCH_CLEAR + 12),
      },
    };
  }

  patchTakeUniforms(uv, base, lens, copyOnly, separable) {
    if (separable) {
      const b1 = (base + 1) * LAYOUT.UNIFORM_STRIDE;
      const rawY0 = uv.getFloat32(b1 + 4, true);
      const rawY1 = uv.getFloat32(b1 + 12, true);
      uv.setFloat32(b1 + 0, 0, true);
      uv.setFloat32(b1 + 4, rawY0 / this.downMid.allocH, true);
      uv.setFloat32(b1 + 8, lens.w / this.downMid.allocW, true);
      uv.setFloat32(b1 + 12, rawY1 / this.downMid.allocH, true);
      uv.setFloat32(b1 + 16, 0, true);
      uv.setFloat32(b1 + 20, 1 / this.downMid.allocH, true);
    }
    if (copyOnly) return;
    const blurBase = base + (separable ? 2 : 1);
    const uMax = lens.w / lens.allocW;
    const vMax = lens.h / lens.allocH;
    const bx = blurBase * LAYOUT.UNIFORM_STRIDE;
    uv.setFloat32(bx + 8, uMax, true);
    uv.setFloat32(bx + 12, vMax, true);
    uv.setFloat32(bx + 16, 1 / lens.allocW, true);
    uv.setFloat32(bx + 20, 0, true);
    const by = (blurBase + 1) * LAYOUT.UNIFORM_STRIDE;
    uv.setFloat32(by + 8, uMax, true);
    uv.setFloat32(by + 12, vMax, true);
    uv.setFloat32(by + 16, 0, true);
    uv.setFloat32(by + 20, 1 / lens.allocH, true);
  }

  uploadUniforms(f, taken, uniformCount) {
    if (uniformCount === 0) return;
    const d = this.device;
    const mem = this.memory.buffer;
    const bytes = uniformCount * LAYOUT.UNIFORM_STRIDE;
    if (taken.length === 0) {
      d.queue.writeBuffer(this.uniforms, 0, mem, f.uniforms, bytes);
      return;
    }
    if (this.uniformScratch === null || this.uniformScratch.byteLength < bytes) {
      this.uniformScratch = new Uint8Array(bytes);
    }
    this.uniformScratch.set(new Uint8Array(mem, f.uniforms, bytes));
    const uv = new DataView(this.uniformScratch.buffer, 0, bytes);
    for (const t of taken) {
      this.patchTakeUniforms(uv, t.uniform, t.lens, t.copyOnly, t.separable);
      if (t.hasRim) {
        this.patchTakeUniforms(uv, t.rimUniform, t.rimLens, false, t.rimSeparable);
      }
    }
    const v = this.view();
    for (let k = 0; k < f.drawCount; k++) {
      const at = f.draws + k * LAYOUT.DRAW_BYTES;
      const pipe = v.getUint32(at + LAYOUT.DRAW_PIPE, true);
      if (pipe !== 3 && pipe !== LAYOUT.PIPE_MATERIAL_GLASS) continue;
      const base = k * LAYOUT.UNIFORM_STRIDE + LAYOUT.UNIFORM_EXTENTS;
      for (let j = 0; j < LAYOUT.PAGE; j++) {
        const slot = v.getUint32(at + LAYOUT.DRAW_PAGES + 4 * j, true);
        if (slot === LAYOUT.NO_SLOT || slot < LAYOUT.LENS_BASE) continue;
        const lens = slot >= RIM_BASE ? this.rimLenses[slot - RIM_BASE] : this.lenses[slot - LAYOUT.LENS_BASE];
        if (lens !== undefined) {
          uv.setFloat32(base + 8 * j, lens.w, true);
          uv.setFloat32(base + 8 * j + 4, lens.h, true);
        }
      }
    }
    d.queue.writeBuffer(this.uniforms, 0, this.uniformScratch, 0, bytes);
  }

  uploadAtlas(f) {
    const atlas = this.textures.get(0)?.texture;
    if (atlas === undefined) return;
    const mem = this.memory.buffer;
    const side = LAYOUT.ATLAS_SIDE;
    const writeRect = (x, y, w, h) => {
      if (w <= 0 || h <= 0) return;
      this.device.queue.writeTexture(
        { texture: atlas, origin: [x, y] },
        mem,
        { offset: f.atlas + y * side + x, bytesPerRow: side, rowsPerImage: h },
        [w, h],
      );
    };
    if (f.dirtyCount > 0 && f.dirtyRects !== 0) {
      const v = this.view();
      for (let k = 0; k < f.dirtyCount; k++) {
        const at = f.dirtyRects + 16 * k;
        writeRect(v.getInt32(at, true), v.getInt32(at + 4, true), v.getInt32(at + 8, true), v.getInt32(at + 12, true));
      }
    } else if (f.dirty[2] > 0 && f.dirty[3] > 0) {
      writeRect(f.dirty[0], f.dirty[1], f.dirty[2], f.dirty[3]);
    }
  }

  uploadFrame(f, instanceBytes, uniformBytes, uniformCount, materialBytes) {
    const d = this.device;
    const v = this.view();
    const mem = this.memory.buffer;
    const grew = this.fit("instances", instanceBytes, GPUBufferUsage.STORAGE) |
      this.fit("uniforms", uniformBytes, GPUBufferUsage.UNIFORM);
    if (f.instanceCount > 0) {
      d.queue.writeBuffer(this.instances, 0, mem, f.instances, f.instanceCount * LAYOUT.INSTANCE_BYTES);
    }
    let maxMidW = 0;
    let maxMidH = 0;
    const taken = Array.from({ length: f.takeCount }, (_, t) => {
      const at = f.takes + t * LAYOUT.TAKE_BYTES;
      const lens = v.getUint32(at + LAYOUT.TAKE_LENS, true);
      const w = v.getUint32(at + LAYOUT.TAKE_WIDTH, true);
      const h = v.getUint32(at + LAYOUT.TAKE_HEIGHT, true);
      const uniform = v.getUint32(at + LAYOUT.TAKE_UNIFORM, true);
      const flags = v.getUint32(at + LAYOUT.TAKE_FLAGS, true);
      const copyOnly = (flags & TAKE_COPY_ONLY) !== 0;
      const separable = (flags & TAKE_SEPARABLE) !== 0;
      const hasRim = (flags & TAKE_HAS_RIM) !== 0;
      const rimSeparable = hasRim && (flags & TAKE_RIM_SEPARABLE) !== 0;
      const rimW = hasRim ? v.getUint32(at + LAYOUT.TAKE_RIM_WIDTH, true) : 0;
      const rimH = hasRim ? v.getUint32(at + LAYOUT.TAKE_RIM_HEIGHT, true) : 0;
      const rimUniform = uniform + (separable ? 4 : 3);
      const midH = separable ? Math.round(v.getFloat32(f.uniforms + (uniform + 1) * LAYOUT.UNIFORM_STRIDE + 28, true)) : 0;
      const rimMidH = rimSeparable
        ? Math.round(v.getFloat32(f.uniforms + (rimUniform + 1) * LAYOUT.UNIFORM_STRIDE + 28, true))
        : 0;
      if (separable) {
        if (w > maxMidW) maxMidW = w;
        if (midH > maxMidH) maxMidH = midH;
      }
      if (rimSeparable) {
        if (rimW > maxMidW) maxMidW = rimW;
        if (rimMidH > maxMidH) maxMidH = rimMidH;
      }
      const rimLens = hasRim ? this.fitRimLens(lens, rimW, rimH) : (this.dropRimLens(lens), null);
      return {
        lens: this.fitLens(lens, w, h, copyOnly),
        rimLens,
        uniform,
        rimUniform,
        element: v.getUint32(at + LAYOUT.TAKE_ELEMENT, true),
        copyOnly,
        separable,
        hasRim,
        rimSeparable,
        scratch: (flags & TAKE_SCRATCH) !== 0,
        midH,
        rimMidH,
      };
    });
    if (maxMidW > 0) this.fitDownMid(maxMidW, maxMidH);
    this.uploadUniforms(f, taken, uniformCount);
    if (f.hasMaterials) {
      const matGrew = this.fit("materials", materialBytes, GPUBufferUsage.STORAGE) |
        this.fit("studio", LAYOUT.STUDIO_BYTES, GPUBufferUsage.UNIFORM);
      if (f.materialCount > 0) {
        d.queue.writeBuffer(this.materials, 0, mem, f.materials, f.materialCount * LAYOUT.MATERIAL_BYTES);
      }
      d.queue.writeBuffer(this.studio, 0, mem, f.studio, LAYOUT.STUDIO_BYTES);
      if (matGrew || this.materialGroup === null) {
        this.materialGroup = d.createBindGroup({
          layout: this.materialLayout,
          entries: [
            { binding: 0, resource: { buffer: this.materials } },
            { binding: 1, resource: { buffer: this.studio, size: LAYOUT.STUDIO_BYTES } },
          ],
        });
      }
    }
    this.uploadAtlas(f);
    if (grew || this.frameGroup === null) {
      this.frameGroup = d.createBindGroup({
        layout: this.frameLayout,
        entries: [
          { binding: 0, resource: { buffer: this.instances } },
          { binding: 1, resource: this.sampler },
          { binding: 2, resource: { buffer: this.uniforms, size: LAYOUT.FRAME_UNIFORM_BYTES } },
        ],
      });
    }
    return taken;
  }

  lensPass(encoder, pipeline, source, into, block, w, h, written) {
    const p = encoder.beginRenderPass({
      colorAttachments: [{ view: into, loadOp: "clear", clearValue: [0, 0, 0, 0], storeOp: "store" }],
      ...written,
    });
    p.setViewport(0, 0, w, h, 0, 1);
    p.setScissorRect(0, 0, w, h);
    p.setPipeline(pipeline);
    p.setBindGroup(0, this.device.createBindGroup({
      layout: this.lensLayout,
      entries: [
        { binding: 0, resource: source },
        { binding: 1, resource: this.sampler },
        { binding: 2, resource: { buffer: this.uniforms, size: LAYOUT.PASS_BYTES } },
      ],
    }), [block * LAYOUT.UNIFORM_STRIDE]);
    p.draw(3);
    p.end();
  }

  drawStep(pass, f, step, bound) {
    const v = this.view();
    const at = f.draws + step * LAYOUT.DRAW_BYTES;
    const count = v.getUint32(at + LAYOUT.DRAW_COUNT, true);
    const pipe = v.getUint32(at + LAYOUT.DRAW_PIPE, true);
    const wanted = pipe === LAYOUT.PIPE_MATERIAL_GLASS ? this.materialGlassPunch : this.pipelines[pipe];
    if (bound !== wanted) {
      pass.setPipeline(wanted);
    }
    pass.setBindGroup(0, this.frameGroup, [step * LAYOUT.UNIFORM_STRIDE]);
    if (pipe === 2 || pipe === 3 || pipe === LAYOUT.PIPE_MATERIAL_GLASS) {
      const slots = Array.from({ length: LAYOUT.PAGE }, (_, k) => v.getUint32(at + LAYOUT.DRAW_PAGES + 4 * k, true));
      pass.setBindGroup(1, this.page(slots));
    } else if (pipe === LAYOUT.PIPE_MATERIAL_OPAQUE || pipe === LAYOUT.PIPE_MATERIAL_GLOW) {
      pass.setBindGroup(1, this.emptyGroup);
    }
    if (pipe === LAYOUT.PIPE_MATERIAL_OPAQUE || pipe === LAYOUT.PIPE_MATERIAL_GLASS || pipe === LAYOUT.PIPE_MATERIAL_GLOW) {
      pass.setBindGroup(2, this.materialGroup);
    }
    if (pipe === LAYOUT.PIPE_MATERIAL_GLASS) {
      const addPipe = this.pipelines[pipe];
      for (let k = 0; k < count; k++) {
        if (k > 0) pass.setPipeline(this.materialGlassPunch);
        pass.draw(6, 1, 0, k);
        pass.setPipeline(addPipe);
        pass.draw(6, 1, 0, k);
      }
      return count > 0 ? addPipe : wanted;
    }
    pass.draw(6, count);
    return wanted;
  }

  ensureScratch(target) {
    if (target.scratch !== null) return target.scratchView;
    const scratch = this.device.createTexture({
      size: [target.w, target.h],
      format: "rgba8unorm",
      usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING,
    });
    target.scratch = scratch;
    target.scratchView = scratch.createView();
    return target.scratchView;
  }

  encodeDown(encoder, source, lens, uniform, separable, midH, beginStamp, endStamp, writes) {
    if (separable) {
      this.lensPass(encoder, this.down, source.view, this.downMid.view, uniform, lens.w, midH, writes(beginStamp, null));
      this.lensPass(encoder, this.down, this.downMid.view, lens.lowView, uniform + 1, lens.w, lens.h, writes(null, endStamp));
    } else {
      this.lensPass(encoder, this.down, source.view, lens.lowView, uniform, lens.w, lens.h, writes(beginStamp, endStamp));
    }
  }

  encodeTake(encoder, source, take, timing, writes) {
    const { lens, rimLens, uniform, rimUniform, element, copyOnly, separable, hasRim, rimSeparable, midH, rimMidH } = take;
    const k0 = timing(element);
    const k0End = k0 === null ? null : k0 + 1;
    this.encodeDown(encoder, source, lens, uniform, separable, midH, k0, hasRim ? null : k0End, writes);
    if (hasRim) {
      this.encodeDown(encoder, source, rimLens, rimUniform, rimSeparable, rimMidH, null, k0End, writes);
    }
    if (copyOnly && !hasRim) return;
    const blurBase = uniform + (separable ? 2 : 1);
    const rimBlurBase = rimUniform + (rimSeparable ? 2 : 1);
    const k1 = timing(element + 0x100000000);
    const k1End = k1 === null ? null : k1 + 1;
    if (!copyOnly) {
      this.lensPass(encoder, this.blur, lens.lowView, lens.otherView, blurBase, lens.w, lens.h, writes(k1, hasRim ? null : k1End));
    }
    if (hasRim) {
      this.lensPass(encoder, this.blur, rimLens.lowView, rimLens.otherView, rimBlurBase, rimLens.w, rimLens.h,
        writes(copyOnly ? k1 : null, k1End));
    }
    const k2 = timing(element + 0x200000000);
    const k2End = k2 === null ? null : k2 + 1;
    if (!copyOnly) {
      this.lensPass(encoder, this.blur, lens.otherView, lens.lowView, blurBase + 1, lens.w, lens.h, writes(k2, hasRim ? null : k2End));
    }
    if (hasRim) {
      this.lensPass(encoder, this.blur, rimLens.otherView, rimLens.lowView, rimBlurBase + 1, rimLens.w, rimLens.h,
        writes(copyOnly ? k2 : null, k2End));
    }
  }

  clampArea(v, ptr, w, h) {
    let ax = Math.max(0, v.getInt32(ptr, true));
    let ay = Math.max(0, v.getInt32(ptr + 4, true));
    let aw = v.getInt32(ptr + 8, true);
    let ah = v.getInt32(ptr + 12, true);
    if (ax >= w || ay >= h || aw <= 0 || ah <= 0) return [0, 0, Math.min(1, w), Math.min(1, h)];
    aw = Math.min(aw, w - ax);
    ah = Math.min(ah, h - ay);
    return [ax, ay, aw, ah];
  }

  encodePrelude(encoder, f, target, taken, timing, writes, passStamps) {
    const v = this.view();
    const scratchView = this.ensureScratch(target);
    const scratchSrc = { view: scratchView, width: f.width, height: f.height };
    let wroteBegin = false;
    for (let s = 0; s < f.composeSteps; s++) {
      const step = v.getUint32(f.steps + 4 * s, true);
      if (step >= LAYOUT.TAKE_STEP) {
        this.encodeTake(encoder, scratchSrc, taken[step - LAYOUT.TAKE_STEP], timing, writes);
        continue;
      }
      if (step < LAYOUT.COMPOSE_STEP) continue;
      const c = step - LAYOUT.COMPOSE_STEP;
      const [ax, ay, aw, ah] = this.clampArea(v, f.composeAreas + 16 * c, f.width, f.height);
      const stamp = passStamps
        ? (() => { const k = timing(-2); return writes(k, k + 1); })()
        : this.timestamps && !wroteBegin ? (wroteBegin = true, writes(0, null)) : {};
      const pass = encoder.beginRenderPass({
        colorAttachments: [{ view: scratchView, clearValue: f.scratchClear, loadOp: "clear", storeOp: "store" }],
        ...stamp,
      });
      pass.setScissorRect(ax, ay, aw, ah);
      let bound = null;
      while (s + 1 < f.composeSteps) {
        const next = v.getUint32(f.steps + 4 * (s + 1), true);
        if (next >= LAYOUT.COMPOSE_STEP) break;
        s++;
        bound = this.drawStep(pass, f, next, bound);
      }
      pass.end();
    }
    return wroteBegin;
  }

  encodeFrame(f, target, taken, row) {
    const d = this.device;
    const v = this.view();
    const encoder = d.createCommandEncoder();
    const timed = [];
    const passStamps = this.timestamps && f.recordPasses;
    let takesLeft = taken.reduce((n, t) => n + (t.scratch ? 0 : 1), 0);
    const timing = (element) => (passStamps ? 2 * timed.push(element) - 2 : null);
    const writes = (begin, end) => (begin === null && end === null ? {} : {
      timestampWrites: {
        querySet: this.querySet,
        ...(begin !== null ? { beginningOfPassWriteIndex: begin } : {}),
        ...(end !== null ? { endOfPassWriteIndex: end } : {}),
      },
    });
    const drawing = (loadOp, stamp) => encoder.beginRenderPass({
      colorAttachments: [{ view: target.view, clearValue: f.clear, loadOp, storeOp: "store" }],
      ...stamp,
    });
    const frameStamp = (begin, end) => (passStamps ? (() => { const k = timing(-1); return writes(k, k + 1); })()
      : this.timestamps ? writes(begin, end) : {});
    if (this.timestamps && !f.recordPasses) timed.push(-1);
    const wroteBegin = f.composeSteps > 0 ? this.encodePrelude(encoder, f, target, taken, timing, writes, passStamps) : false;
    const mainSrc = { view: target.view, width: f.width, height: f.height };
    let pass = drawing("clear", frameStamp(wroteBegin ? null : 0, takesLeft === 0 ? 1 : null));
    let bound = null;
    for (let s = f.composeSteps; s < f.stepCount; s++) {
      let step = v.getUint32(f.steps + 4 * s, true);
      if (step >= LAYOUT.TAKE_STEP) {
        pass.end();
        for (;;) {
          takesLeft--;
          this.encodeTake(encoder, mainSrc, taken[step - LAYOUT.TAKE_STEP], timing, writes);
          if (s + 1 < f.stepCount && v.getUint32(f.steps + 4 * (s + 1), true) >= LAYOUT.TAKE_STEP) {
            s++;
            step = v.getUint32(f.steps + 4 * s, true);
            continue;
          }
          break;
        }
        pass = drawing("load", frameStamp(null, takesLeft === 0 ? 1 : null));
        bound = null;
        continue;
      }
      bound = this.drawStep(pass, f, step, bound);
    }
    pass.end();
    if (target.canvas !== null) {
      const shown = target.canvas.getCurrentTexture();
      encoder.copyTextureToTexture(
        { texture: target.texture },
        { texture: shown },
        [Math.min(f.width, shown.width), Math.min(f.height, shown.height)],
      );
    }
    let stamps = null;
    if (this.timestamps) {
      const queries = 2 * timed.length;
      stamps = d.createBuffer({ size: queries * 8, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST });
      this.stamps.add(stamps);
      encoder.resolveQuerySet(this.querySet, 0, queries, this.resolved, 0);
      encoder.copyBufferToBuffer(this.resolved, 0, stamps, 0, queries * 8);
    }
    let readback = null;
    if (f.capture) {
      readback = {
        buffer: d.createBuffer({ size: row * f.height, usage: GPUBufferUsage.MAP_READ | GPUBufferUsage.COPY_DST }),
        row,
        pixels: null,
        failure: null,
        dropped: false,
      };
      encoder.copyTextureToBuffer(
        { texture: target.texture },
        { buffer: readback.buffer, bytesPerRow: row, rowsPerImage: f.height },
        [f.width, f.height],
      );
    }
    return { commands: encoder.finish(), timed, stamps, readback };
  }

  scheduleReadbacks(f, target, timed, stamps, readback) {
    const token = this.opened;
    const entry = { done: false };
    this.frames.set(f.frame, entry);
    while (this.frames.size > 8) {
      const oldest = this.frames.keys().next().value;
      this.frames.delete(oldest);
      this.times.delete(oldest);
    }
    if (stamps !== null) {
      const kept = (t) => {
        if (this.frames.get(f.frame) !== entry) return;
        this.times.set(f.frame, t);
        entry.done = true;
      };
      this.track(stamps.mapAsync(GPUMapMode.READ).then(() => {
        if (this.opened !== token) return;
        const t = new BigUint64Array(stamps.getMappedRange());
        kept(timed.map((element, k) => [Number(t[2 * k]), Number(t[2 * k + 1]), element]));
        this.stamps.delete(stamps);
        stamps.destroy();
      }, (e) => {
        if (this.opened !== token) return;
        this.stamps.delete(stamps);
        stamps.destroy();
        this.fail(`timing frame ${f.frame}: ${e?.message ?? e}`);
      }));
    } else {
      this.track(this.device.queue.onSubmittedWorkDone().then(() => {
        if (this.opened !== token) return;
        entry.done = true;
      }, (e) => {
        if (this.opened !== token) return;
        this.fail(`completing frame ${f.frame}: ${e?.message ?? e}`);
      }));
    }
    if (readback !== null) {
      this.drop(target.readback);
      target.readback = readback;
      this.track(readback.buffer.mapAsync(GPUMapMode.READ).then(() => {
        if (readback.dropped) return;
        const padded = new Uint8Array(readback.buffer.getMappedRange());
        const pixels = new Uint8Array(f.width * f.height * 4);
        for (let y = 0; y < f.height; y++) {
          pixels.set(padded.subarray(y * readback.row, y * readback.row + f.width * 4), y * f.width * 4);
        }
        readback.pixels = pixels;
        readback.buffer.destroy();
      }, (e) => {
        if (readback.dropped) return;
        readback.failure = `reading frame ${f.frame} back: ${e?.message ?? e}`;
        readback.buffer.destroy();
        if (this.opened === token) this.fail(readback.failure);
      }));
    }
  }

  validateTakes(f) {
    const v = this.view();
    let takeUniforms = 0;
    for (let t = 0; t < f.takeCount; t++) {
      const at = f.takes + t * LAYOUT.TAKE_BYTES;
      const flags = v.getUint32(at + LAYOUT.TAKE_FLAGS, true);
      const copyOnly = (flags & TAKE_COPY_ONLY) !== 0;
      const separable = (flags & TAKE_SEPARABLE) !== 0;
      const hasRim = (flags & TAKE_HAS_RIM) !== 0;
      const rimSeparable = hasRim && (flags & TAKE_RIM_SEPARABLE) !== 0;
      takeUniforms += (separable ? 4 : 3) + (hasRim ? (rimSeparable ? 4 : 3) : 0);
      if ((!copyOnly || hasRim) && this.blur === undefined) {
        return { error: `the frame blurs a lens's backdrop: ${this.blurDeclined ?? "the blur pass was not made"}` };
      }
      const tw = v.getUint32(at + LAYOUT.TAKE_WIDTH, true);
      const th = v.getUint32(at + LAYOUT.TAKE_HEIGHT, true);
      const too = this.tooLarge(tw, th);
      if (too !== null) return { error: too };
      const u = v.getUint32(at + LAYOUT.TAKE_UNIFORM, true);
      if (separable) {
        const midH = Math.round(v.getFloat32(f.uniforms + (u + 1) * LAYOUT.UNIFORM_STRIDE + 28, true));
        const tooMid = this.tooLarge(tw, midH);
        if (tooMid !== null) return { error: tooMid };
      }
      if (hasRim) {
        const rw = v.getUint32(at + LAYOUT.TAKE_RIM_WIDTH, true);
        const rh = v.getUint32(at + LAYOUT.TAKE_RIM_HEIGHT, true);
        const tooRim = this.tooLarge(rw, rh);
        if (tooRim !== null) return { error: tooRim };
        if (rimSeparable) {
          const ru = u + (separable ? 4 : 3);
          const rimMidH = Math.round(v.getFloat32(f.uniforms + (ru + 1) * LAYOUT.UNIFORM_STRIDE + 28, true));
          const tooRimMid = this.tooLarge(rw, rimMidH);
          if (tooRimMid !== null) return { error: tooRimMid };
        }
      }
    }
    return { error: null, takeUniforms };
  }

  frame(args) {
    const f = this.decodeFrame(args);
    const target = this.targets.get(f.id);
    if (target === undefined) return this.failed(`no target ${f.id}`);
    if (f.takeCount > 0 && (this.declined !== null || this.down === undefined)) {
      return this.failed(`the frame takes a lens's backdrop: ${this.declined ?? "the down pass was not made"}`);
    }
    const v = this.view();
    const checked = this.validateTakes(f);
    if (checked.error !== null) return this.failed(checked.error);
    const takeUniforms = checked.takeUniforms;
    const limits = this.device.limits;
    const uniformCount = f.drawCount + takeUniforms;
    const instanceBytes = Math.max(f.instanceCount, 1) * LAYOUT.INSTANCE_BYTES;
    const uniformBytes = Math.max(uniformCount, 1) * LAYOUT.UNIFORM_STRIDE;
    const materialBytes = f.hasMaterials ? Math.max(f.materialCount, 1) * LAYOUT.MATERIAL_BYTES : 0;
    const row = Math.ceil((f.width * 4) / 256) * 256;
    const maxStorage = Math.min(limits.maxStorageBufferBindingSize, limits.maxBufferSize);
    if (instanceBytes > maxStorage) {
      return this.failed(`the frame's ${f.instanceCount} instances take ${instanceBytes} bytes, past the device's ${maxStorage}`);
    }
    if (materialBytes > maxStorage) {
      return this.failed(`the frame's ${f.materialCount} materials take ${materialBytes} bytes, past the device's ${maxStorage}`);
    }
    if (uniformBytes > limits.maxBufferSize) {
      return this.failed(`the frame's ${f.drawCount} draws and ${f.takeCount} backdrops take ${uniformBytes} bytes of uniforms, past the device's ${limits.maxBufferSize}`);
    }
    if (f.capture && row * f.height > limits.maxBufferSize) {
      return this.failed(`the captured frame takes ${row * f.height} bytes, past the device's ${limits.maxBufferSize}`);
    }
    const t0 = performance.now();
    const taken = this.uploadFrame(f, instanceBytes, uniformBytes, uniformCount, materialBytes);
    const t1 = performance.now();
    const { commands, timed, stamps, readback } = this.encodeFrame(f, target, taken, row);
    const t2 = performance.now();
    this.device.queue.submit([commands]);
    const t3 = performance.now();
    this.scheduleReadbacks(f, target, timed, stamps, readback);
    v.setFloat64(args + LAYOUT.ARGS_SPANS_MS, t1 - t0, true);
    v.setFloat64(args + LAYOUT.ARGS_SPANS_MS + 8, t2 - t1, true);
    v.setFloat64(args + LAYOUT.ARGS_SPANS_MS + 16, t3 - t2, true);
    return 1;
  }
}
