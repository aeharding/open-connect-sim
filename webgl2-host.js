// SPDX-License-Identifier: AGPL-3.0-or-later
// WebGL2 command-stream executor for cmu-host-gl-v1 (runs synchronously inside Web Worker
// on an OffscreenCanvas transferred from the page for true 60 FPS GPU rendering).

const textDec = new TextDecoder('utf-8');
const textEnc = new TextEncoder();

const GL_UNSIGNED_SHORT_4_4_4_4 = 0x8033;
const GL_UNSIGNED_SHORT_5_5_5_1 = 0x8034;
const GL_UNSIGNED_SHORT_5_6_5 = 0x8363;
const GL_BGRA_EXT = 0x80E1;

function makePixelView(u8Slice, type) {
  if (
    type === GL_UNSIGNED_SHORT_5_6_5 ||
    type === GL_UNSIGNED_SHORT_4_4_4_4 ||
    type === GL_UNSIGNED_SHORT_5_5_5_1
  ) {
    // Copy to 2-byte aligned buffer if needed
    if ((u8Slice.byteOffset & 1) === 0) {
      return new Uint16Array(u8Slice.buffer, u8Slice.byteOffset, u8Slice.byteLength >>> 1);
    }
    const copy = u8Slice.slice();
    return new Uint16Array(copy.buffer);
  }
  return u8Slice;
}

function swizzleBgraToRgba(u8) {
  const out = new Uint8Array(u8.byteLength);
  for (let i = 0; i + 3 < u8.byteLength; i += 4) {
    out[i + 0] = u8[i + 2];
    out[i + 1] = u8[i + 1];
    out[i + 2] = u8[i + 0];
    out[i + 3] = u8[i + 3];
  }
  return out;
}

export class WebGL2HostRenderer {
  constructor(canvas, onSwap) {
    this.canvas = canvas;
    this.onSwap = onSwap || null;
    this.gl = canvas.getContext('webgl2', {
      alpha: false,
      depth: true,
      stencil: true,
      antialias: false,
      preserveDrawingBuffer: true,
      premultipliedAlpha: false,
      powerPreference: 'high-performance',
    });
    if (!this.gl) {
      throw new Error('WebGL2 context unavailable on OffscreenCanvas');
    }
    this.buffers = new Map();
    this.textures = new Map();
    this.framebuffers = new Map();
    this.renderbuffers = new Map();
    this.shaders = new Map();      // id -> { obj, type }
    this.programs = new Map();     // id -> { obj, locs: [], locMap: Map }
    this.curProgId = 0;
    this.swapCount = 0;
  }

  _writeU32(respU8, respDv, off, v) {
    if (off + 4 <= respU8.byteLength) respDv.setUint32(off, v >>> 0, true);
  }
  _writeI32(respU8, respDv, off, v) {
    if (off + 4 <= respU8.byteLength) respDv.setInt32(off, v | 0, true);
  }
  _writeF32(respU8, respDv, off, v) {
    if (off + 4 <= respU8.byteLength) respDv.setFloat32(off, v, true);
  }

  _populateProgramUniforms(progRec) {
    const gl = this.gl;
    progRec.locs = [];
    progRec.locMap.clear();
    const numUniforms = gl.getProgramParameter(progRec.obj, gl.ACTIVE_UNIFORMS) | 0;
    for (let i = 0; i < numUniforms; i++) {
      const info = gl.getActiveUniform(progRec.obj, i);
      if (!info) continue;
      if (info.size > 1 && info.name.endsWith('[0]')) {
        const stem = info.name.slice(0, -3);
        const baseId = progRec.locs.length;
        for (let k = 0; k < info.size; k++) {
          const elemName = `${stem}[${k}]`;
          const loc = gl.getUniformLocation(progRec.obj, elemName);
          progRec.locs.push(loc);
          progRec.locMap.set(elemName, baseId + k);
        }
        progRec.locMap.set(stem, baseId);
      } else {
        const loc = gl.getUniformLocation(progRec.obj, info.name);
        const id = progRec.locs.length;
        progRec.locs.push(loc);
        progRec.locMap.set(info.name, id);
      }
    }
  }

  _getUniformLocationId(progId, name) {
    const progRec = this.programs.get(progId);
    if (!progRec) return -1;
    const cached = progRec.locMap.get(name);
    if (cached !== undefined) {
      return progRec.locs[cached] !== null ? cached : -1;
    }
    const loc = this.gl.getUniformLocation(progRec.obj, name);
    if (!loc) return -1;
    const id = progRec.locs.length;
    progRec.locs.push(loc);
    progRec.locMap.set(name, id);
    return id;
  }

  executeBatch(cmdU8, respU8) {
    const gl = this.gl;
    const dv = new DataView(cmdU8.buffer, cmdU8.byteOffset, cmdU8.byteLength);
    const respDv = respU8 && respU8.byteLength > 0
      ? new DataView(respU8.buffer, respU8.byteOffset, respU8.byteLength)
      : null;
    let respLen = 0;
    let pos = 0;
    const end = cmdU8.byteLength;

    while (pos + 8 <= end) {
      const op = dv.getUint32(pos, true);
      const total = dv.getUint32(pos + 4, true);
      if (total < 8 || pos + total > end) break;
      const p = pos + 8;

      switch (op) {
        case 1: { // EGL_INIT
          const w = dv.getInt32(p, true);
          const h = dv.getInt32(p + 4, true);
          if (w > 0 && h > 0 && (this.canvas.width !== w || this.canvas.height !== h)) {
            this.canvas.width = w;
            this.canvas.height = h;
          }
          gl.viewport(0, 0, this.canvas.width, this.canvas.height);
          break;
        }
        case 2: { // EGL_SWAP
          gl.flush();
          this.swapCount++;
          if (this.onSwap) this.onSwap(this.swapCount);
          break;
        }
        case 10: // VIEWPORT
          gl.viewport(dv.getInt32(p, true), dv.getInt32(p + 4, true), dv.getInt32(p + 8, true), dv.getInt32(p + 12, true));
          break;
        case 11: // SCISSOR
          gl.scissor(dv.getInt32(p, true), dv.getInt32(p + 4, true), dv.getInt32(p + 8, true), dv.getInt32(p + 12, true));
          break;
        case 12: // ENABLE
          gl.enable(dv.getUint32(p, true));
          break;
        case 13: // DISABLE
          gl.disable(dv.getUint32(p, true));
          break;
        case 14: // CLEAR_COLOR
          gl.clearColor(dv.getFloat32(p, true), dv.getFloat32(p + 4, true), dv.getFloat32(p + 8, true), dv.getFloat32(p + 12, true));
          break;
        case 15: // CLEAR_DEPTHF
          gl.clearDepth(dv.getFloat32(p, true));
          break;
        case 16: // CLEAR_STENCIL
          gl.clearStencil(dv.getInt32(p, true));
          break;
        case 17: // CLEAR
          gl.clear(dv.getUint32(p, true));
          break;
        case 18: // COLOR_MASK
          gl.colorMask(dv.getUint32(p, true) !== 0, dv.getUint32(p + 4, true) !== 0, dv.getUint32(p + 8, true) !== 0, dv.getUint32(p + 12, true) !== 0);
          break;
        case 19: // DEPTH_MASK
          gl.depthMask(dv.getUint32(p, true) !== 0);
          break;
        case 20: // DEPTH_FUNC
          gl.depthFunc(dv.getUint32(p, true));
          break;
        case 21: // DEPTH_RANGEF
          gl.depthRange(dv.getFloat32(p, true), dv.getFloat32(p + 4, true));
          break;
        case 22: // CULL_FACE
          gl.cullFace(dv.getUint32(p, true));
          break;
        case 23: // FRONT_FACE
          gl.frontFace(dv.getUint32(p, true));
          break;
        case 24: // POLYGON_OFFSET
          gl.polygonOffset(dv.getFloat32(p, true), dv.getFloat32(p + 4, true));
          break;
        case 25: // BLEND_COLOR
          gl.blendColor(dv.getFloat32(p, true), dv.getFloat32(p + 4, true), dv.getFloat32(p + 8, true), dv.getFloat32(p + 12, true));
          break;
        case 26: // BLEND_EQUATION_SEP
          gl.blendEquationSeparate(dv.getUint32(p, true), dv.getUint32(p + 4, true));
          break;
        case 27: // BLEND_FUNC_SEP
          gl.blendFuncSeparate(dv.getUint32(p, true), dv.getUint32(p + 4, true), dv.getUint32(p + 8, true), dv.getUint32(p + 12, true));
          break;
        case 28: // STENCIL_FUNC_SEP
          gl.stencilFuncSeparate(dv.getUint32(p, true), dv.getUint32(p + 4, true), dv.getInt32(p + 8, true), dv.getUint32(p + 12, true));
          break;
        case 29: // STENCIL_OP_SEP
          gl.stencilOpSeparate(dv.getUint32(p, true), dv.getUint32(p + 4, true), dv.getUint32(p + 8, true), dv.getUint32(p + 12, true));
          break;
        case 30: // STENCIL_MASK_SEP
          gl.stencilMaskSeparate(dv.getUint32(p, true), dv.getUint32(p + 4, true));
          break;
        case 31: // HINT
          gl.hint(dv.getUint32(p, true), dv.getUint32(p + 4, true));
          break;
        case 32: // PIXEL_STOREI
          gl.pixelStorei(dv.getUint32(p, true), dv.getInt32(p + 4, true));
          break;

        // Buffers
        case 40: { // GEN_BUFFERS
          const n = dv.getUint32(p, true);
          for (let i = 0; i < n; i++) {
            this.buffers.set(dv.getUint32(p + 4 + i * 4, true), gl.createBuffer());
          }
          break;
        }
        case 41: { // DELETE_BUFFERS
          const n = dv.getUint32(p, true);
          for (let i = 0; i < n; i++) {
            const id = dv.getUint32(p + 4 + i * 4, true);
            const obj = this.buffers.get(id);
            if (obj) { gl.deleteBuffer(obj); this.buffers.delete(id); }
          }
          break;
        }
        case 42: { // BIND_BUFFER
          const target = dv.getUint32(p, true);
          const id = dv.getUint32(p + 4, true);
          gl.bindBuffer(target, id ? (this.buffers.get(id) || null) : null);
          break;
        }
        case 43: { // BUFFER_DATA
          const target = dv.getUint32(p, true);
          const size = dv.getUint32(p + 4, true);
          const usage = dv.getUint32(p + 8, true);
          const hasData = dv.getUint32(p + 12, true);
          if (hasData) {
            gl.bufferData(target, cmdU8.subarray(p + 16, p + 16 + size), usage);
          } else {
            gl.bufferData(target, size, usage);
          }
          break;
        }
        case 44: { // BUFFER_SUB_DATA
          const target = dv.getUint32(p, true);
          const offset = dv.getUint32(p + 4, true);
          const size = dv.getUint32(p + 8, true);
          gl.bufferSubData(target, offset, cmdU8.subarray(p + 12, p + 12 + size));
          break;
        }

        // Textures
        case 50: { // GEN_TEXTURES
          const n = dv.getUint32(p, true);
          for (let i = 0; i < n; i++) {
            this.textures.set(dv.getUint32(p + 4 + i * 4, true), gl.createTexture());
          }
          break;
        }
        case 51: { // DELETE_TEXTURES
          const n = dv.getUint32(p, true);
          for (let i = 0; i < n; i++) {
            const id = dv.getUint32(p + 4 + i * 4, true);
            const obj = this.textures.get(id);
            if (obj) { gl.deleteTexture(obj); this.textures.delete(id); }
          }
          break;
        }
        case 52: // ACTIVE_TEXTURE
          gl.activeTexture(dv.getUint32(p, true));
          break;
        case 53: { // BIND_TEXTURE
          const target = dv.getUint32(p, true);
          const id = dv.getUint32(p + 4, true);
          gl.bindTexture(target, id ? (this.textures.get(id) || null) : null);
          break;
        }
        case 54: { // TEX_IMAGE_2D
          const target = dv.getUint32(p, true);
          const level = dv.getInt32(p + 4, true);
          let ifmt = dv.getInt32(p + 8, true);
          const w = dv.getInt32(p + 12, true);
          const h = dv.getInt32(p + 16, true);
          const border = dv.getInt32(p + 20, true);
          let fmt = dv.getUint32(p + 24, true);
          const type = dv.getUint32(p + 28, true);
          const hasData = dv.getUint32(p + 32, true);
          const blen = dv.getUint32(p + 36, true);
          let view = null;
          if (hasData) {
            let raw = cmdU8.subarray(p + 40, p + 40 + blen);
            if (fmt === GL_BGRA_EXT) {
              raw = swizzleBgraToRgba(raw);
              fmt = gl.RGBA;
            }
            view = makePixelView(raw, type);
          } else if (fmt === GL_BGRA_EXT) {
            fmt = gl.RGBA;
          }
          if (ifmt === GL_BGRA_EXT) ifmt = gl.RGBA;
          gl.texImage2D(target, level, ifmt, w, h, border, fmt, type, view);
          break;
        }
        case 55: { // TEX_SUB_IMAGE_2D
          const target = dv.getUint32(p, true);
          const level = dv.getInt32(p + 4, true);
          const xoff = dv.getInt32(p + 8, true);
          const yoff = dv.getInt32(p + 12, true);
          const w = dv.getInt32(p + 16, true);
          const h = dv.getInt32(p + 20, true);
          let fmt = dv.getUint32(p + 24, true);
          const type = dv.getUint32(p + 28, true);
          const blen = dv.getUint32(p + 32, true);
          let raw = cmdU8.subarray(p + 36, p + 36 + blen);
          if (fmt === GL_BGRA_EXT) {
            raw = swizzleBgraToRgba(raw);
            fmt = gl.RGBA;
          }
          gl.texSubImage2D(target, level, xoff, yoff, w, h, fmt, type, makePixelView(raw, type));
          break;
        }
        case 56: // COPY_TEX_SUB_IMAGE_2D
          gl.copyTexSubImage2D(
            dv.getUint32(p, true), dv.getInt32(p + 4, true),
            dv.getInt32(p + 8, true), dv.getInt32(p + 12, true),
            dv.getInt32(p + 16, true), dv.getInt32(p + 20, true),
            dv.getInt32(p + 24, true), dv.getInt32(p + 28, true)
          );
          break;
        case 57: // TEX_PARAMETERI
          gl.texParameteri(dv.getUint32(p, true), dv.getUint32(p + 4, true), dv.getInt32(p + 8, true));
          break;
        case 58: // TEX_PARAMETERF
          gl.texParameterf(dv.getUint32(p, true), dv.getUint32(p + 4, true), dv.getFloat32(p + 8, true));
          break;
        case 59: // GENERATE_MIPMAP
          gl.generateMipmap(dv.getUint32(p, true));
          break;

        // Framebuffers & Renderbuffers
        case 60: { // GEN_FRAMEBUFFERS
          const n = dv.getUint32(p, true);
          for (let i = 0; i < n; i++) {
            this.framebuffers.set(dv.getUint32(p + 4 + i * 4, true), gl.createFramebuffer());
          }
          break;
        }
        case 61: { // DELETE_FRAMEBUFFERS
          const n = dv.getUint32(p, true);
          for (let i = 0; i < n; i++) {
            const id = dv.getUint32(p + 4 + i * 4, true);
            const obj = this.framebuffers.get(id);
            if (obj) { gl.deleteFramebuffer(obj); this.framebuffers.delete(id); }
          }
          break;
        }
        case 62: { // BIND_FRAMEBUFFER
          const target = dv.getUint32(p, true);
          const id = dv.getUint32(p + 4, true);
          gl.bindFramebuffer(target, id ? (this.framebuffers.get(id) || null) : null);
          break;
        }
        case 63: { // FRAMEBUFFER_TEXTURE_2D
          const target = dv.getUint32(p, true);
          const att = dv.getUint32(p + 4, true);
          const ttarget = dv.getUint32(p + 8, true);
          const tid = dv.getUint32(p + 12, true);
          const lvl = dv.getInt32(p + 16, true);
          gl.framebufferTexture2D(target, att, ttarget, tid ? (this.textures.get(tid) || null) : null, lvl);
          break;
        }
        case 64: { // FRAMEBUFFER_RENDERBUFFER
          const target = dv.getUint32(p, true);
          const att = dv.getUint32(p + 4, true);
          const rbt = dv.getUint32(p + 8, true);
          const rbid = dv.getUint32(p + 12, true);
          gl.framebufferRenderbuffer(target, att, rbt, rbid ? (this.renderbuffers.get(rbid) || null) : null);
          break;
        }
        case 65: { // GEN_RENDERBUFFERS
          const n = dv.getUint32(p, true);
          for (let i = 0; i < n; i++) {
            this.renderbuffers.set(dv.getUint32(p + 4 + i * 4, true), gl.createRenderbuffer());
          }
          break;
        }
        case 66: { // DELETE_RENDERBUFFERS
          const n = dv.getUint32(p, true);
          for (let i = 0; i < n; i++) {
            const id = dv.getUint32(p + 4 + i * 4, true);
            const obj = this.renderbuffers.get(id);
            if (obj) { gl.deleteRenderbuffer(obj); this.renderbuffers.delete(id); }
          }
          break;
        }
        case 67: { // BIND_RENDERBUFFER
          const target = dv.getUint32(p, true);
          const id = dv.getUint32(p + 4, true);
          gl.bindRenderbuffer(target, id ? (this.renderbuffers.get(id) || null) : null);
          break;
        }
        case 68: { // RENDERBUFFER_STORAGE
          const target = dv.getUint32(p, true);
          let ifmt = dv.getUint32(p + 4, true);
          if (ifmt === gl.RGBA) ifmt = gl.RGBA8;
          else if (ifmt === gl.RGB) ifmt = gl.RGB8;
          gl.renderbufferStorage(target, ifmt, dv.getInt32(p + 8, true), dv.getInt32(p + 12, true));
          break;
        }

        // Shaders & Programs
        case 70: { // CREATE_SHADER
          const id = dv.getUint32(p, true);
          const type = dv.getUint32(p + 4, true);
          this.shaders.set(id, { obj: gl.createShader(type), type });
          break;
        }
        case 71: { // DELETE_SHADER
          const id = dv.getUint32(p, true);
          const rec = this.shaders.get(id);
          if (rec) { gl.deleteShader(rec.obj); this.shaders.delete(id); }
          break;
        }
        case 72: { // SHADER_SOURCE
          const id = dv.getUint32(p, true);
          const slen = dv.getUint32(p + 4, true);
          const rec = this.shaders.get(id);
          if (rec) {
            let src = textDec.decode(cmdU8.subarray(p + 8, p + 8 + slen));
            if (rec.type === gl.FRAGMENT_SHADER && !src.includes('precision ') && !src.trimStart().startsWith('#version')) {
              src = 'precision mediump float;\n' + src;
            }
            gl.shaderSource(rec.obj, src);
          }
          break;
        }
        case 73: { // COMPILE_SHADER
          const id = dv.getUint32(p, true);
          const rec = this.shaders.get(id);
          if (rec) {
            gl.compileShader(rec.obj);
            if (!gl.getShaderParameter(rec.obj, gl.COMPILE_STATUS)) {
              console.warn('[HostGL] shader compile error:', gl.getShaderInfoLog(rec.obj));
            }
          }
          break;
        }
        case 74: { // CREATE_PROGRAM
          const id = dv.getUint32(p, true);
          this.programs.set(id, { obj: gl.createProgram(), locs: [], locMap: new Map() });
          break;
        }
        case 75: { // DELETE_PROGRAM
          const id = dv.getUint32(p, true);
          const rec = this.programs.get(id);
          if (rec) { gl.deleteProgram(rec.obj); this.programs.delete(id); }
          break;
        }
        case 76: { // ATTACH_SHADER
          const pr = this.programs.get(dv.getUint32(p, true));
          const sh = this.shaders.get(dv.getUint32(p + 4, true));
          if (pr && sh) gl.attachShader(pr.obj, sh.obj);
          break;
        }
        case 77: { // DETACH_SHADER
          const pr = this.programs.get(dv.getUint32(p, true));
          const sh = this.shaders.get(dv.getUint32(p + 4, true));
          if (pr && sh) gl.detachShader(pr.obj, sh.obj);
          break;
        }
        case 78: { // BIND_ATTRIB_LOCATION
          const pr = this.programs.get(dv.getUint32(p, true));
          const idx = dv.getUint32(p + 4, true);
          const nlen = dv.getUint32(p + 8, true);
          const name = textDec.decode(cmdU8.subarray(p + 12, p + 12 + nlen));
          if (pr) gl.bindAttribLocation(pr.obj, idx, name);
          break;
        }
        case 79: { // LINK_PROGRAM
          const pr = this.programs.get(dv.getUint32(p, true));
          if (pr) {
            gl.linkProgram(pr.obj);
            if (!gl.getProgramParameter(pr.obj, gl.LINK_STATUS)) {
              console.warn('[HostGL] program link error:', gl.getProgramInfoLog(pr.obj));
            }
            this._populateProgramUniforms(pr);
          }
          break;
        }
        case 80: { // VALIDATE_PROGRAM
          const pr = this.programs.get(dv.getUint32(p, true));
          if (pr) gl.validateProgram(pr.obj);
          break;
        }
        case 81: { // USE_PROGRAM
          const id = dv.getUint32(p, true);
          this.curProgId = id;
          const pr = id ? this.programs.get(id) : null;
          gl.useProgram(pr ? pr.obj : null);
          break;
        }

        // Vertex Attribs & Uniforms
        case 90:
          gl.enableVertexAttribArray(dv.getUint32(p, true));
          break;
        case 91:
          gl.disableVertexAttribArray(dv.getUint32(p, true));
          break;
        case 92:
          gl.vertexAttribPointer(
            dv.getUint32(p, true), dv.getInt32(p + 4, true), dv.getUint32(p + 8, true),
            dv.getUint32(p + 12, true) !== 0, dv.getInt32(p + 16, true), dv.getUint32(p + 20, true)
          );
          break;
        case 93:
          gl.vertexAttrib4f(
            dv.getUint32(p, true), dv.getFloat32(p + 4, true), dv.getFloat32(p + 8, true),
            dv.getFloat32(p + 12, true), dv.getFloat32(p + 16, true)
          );
          break;
        case 94: { // UNIFORM_FV
          const locId = dv.getInt32(p, true);
          const comps = dv.getUint32(p + 4, true);
          const count = dv.getUint32(p + 8, true);
          const pr = this.programs.get(this.curProgId);
          const loc = pr ? pr.locs[locId] : null;
          if (loc) {
            const f32 = new Float32Array(cmdU8.buffer, cmdU8.byteOffset + p + 12, count * comps);
            if (comps === 1) gl.uniform1fv(loc, f32);
            else if (comps === 2) gl.uniform2fv(loc, f32);
            else if (comps === 3) gl.uniform3fv(loc, f32);
            else if (comps === 4) gl.uniform4fv(loc, f32);
          }
          break;
        }
        case 95: { // UNIFORM_IV
          const locId = dv.getInt32(p, true);
          const comps = dv.getUint32(p + 4, true);
          const count = dv.getUint32(p + 8, true);
          const pr = this.programs.get(this.curProgId);
          const loc = pr ? pr.locs[locId] : null;
          if (loc) {
            const i32 = new Int32Array(cmdU8.buffer, cmdU8.byteOffset + p + 12, count * comps);
            if (comps === 1) gl.uniform1iv(loc, i32);
            else if (comps === 2) gl.uniform2iv(loc, i32);
            else if (comps === 3) gl.uniform3iv(loc, i32);
            else if (comps === 4) gl.uniform4iv(loc, i32);
          }
          break;
        }
        case 96: { // UNIFORM_MATRIX_FV
          const locId = dv.getInt32(p, true);
          const dim = dv.getUint32(p + 4, true);
          const count = dv.getUint32(p + 8, true);
          const transp = dv.getUint32(p + 12, true) !== 0;
          const pr = this.programs.get(this.curProgId);
          const loc = pr ? pr.locs[locId] : null;
          if (loc) {
            const f32 = new Float32Array(cmdU8.buffer, cmdU8.byteOffset + p + 16, count * dim * dim);
            if (dim === 2) gl.uniformMatrix2fv(loc, transp, f32);
            else if (dim === 3) gl.uniformMatrix3fv(loc, transp, f32);
            else if (dim === 4) gl.uniformMatrix4fv(loc, transp, f32);
          }
          break;
        }

        // Draw
        case 100: // DRAW_ARRAYS
          gl.drawArrays(dv.getUint32(p, true), dv.getInt32(p + 4, true), dv.getInt32(p + 8, true));
          break;
        case 101: // DRAW_ELEMENTS
          gl.drawElements(dv.getUint32(p, true), dv.getInt32(p + 4, true), dv.getUint32(p + 8, true), dv.getUint32(p + 12, true));
          break;
        case 102:
          gl.flush();
          break;
        case 103:
          gl.finish();
          break;

        // Synchronous Queries & Readback
        case 110: { // GET_ERROR
          if (respDv) {
            this._writeU32(respU8, respDv, 0, gl.getError());
            respLen = 4;
          }
          break;
        }
        case 111: { // GET_SHADERIV
          const rec = this.shaders.get(dv.getUint32(p, true));
          const pname = dv.getUint32(p + 4, true);
          let val = 0;
          if (rec) {
            if (pname === 0x8B84 /* GL_INFO_LOG_LENGTH */) {
              const log = gl.getShaderInfoLog(rec.obj) || '';
              val = log.length > 0 ? log.length + 1 : 0;
            } else if (pname === 0x8B88 /* GL_SHADER_SOURCE_LENGTH */) {
              const src = gl.getShaderSource(rec.obj) || '';
              val = src.length > 0 ? src.length + 1 : 0;
            } else {
              const res = gl.getShaderParameter(rec.obj, pname);
              val = typeof res === 'boolean' ? (res ? 1 : 0) : (res | 0);
            }
          }
          if (respDv) { this._writeI32(respU8, respDv, 0, val); respLen = 4; }
          break;
        }
        case 112: { // GET_SHADER_INFO_LOG
          const rec = this.shaders.get(dv.getUint32(p, true));
          const logBytes = textEnc.encode(rec ? (gl.getShaderInfoLog(rec.obj) || '') : '');
          if (respDv) {
            const copy = Math.min(logBytes.byteLength, respU8.byteLength - 4);
            this._writeU32(respU8, respDv, 0, copy);
            if (copy > 0) respU8.set(logBytes.subarray(0, copy), 4);
            respLen = 4 + copy;
          }
          break;
        }
        case 113: { // GET_PROGRAMIV
          const pr = this.programs.get(dv.getUint32(p, true));
          const pname = dv.getUint32(p + 4, true);
          let val = 0;
          if (pr) {
            if (pname === 0x8B84 /* GL_INFO_LOG_LENGTH */) {
              const log = gl.getProgramInfoLog(pr.obj) || '';
              val = log.length > 0 ? log.length + 1 : 0;
            } else if (pname === 0x8B8A /* GL_ACTIVE_ATTRIBUTE_MAX_LENGTH */) {
              const n = gl.getProgramParameter(pr.obj, gl.ACTIVE_ATTRIBUTES) | 0;
              let mx = 0;
              for (let i = 0; i < n; i++) {
                const info = gl.getActiveAttrib(pr.obj, i);
                if (info && info.name.length + 1 > mx) mx = info.name.length + 1;
              }
              val = mx;
            } else if (pname === 0x8B87 /* GL_ACTIVE_UNIFORM_MAX_LENGTH */) {
              const n = gl.getProgramParameter(pr.obj, gl.ACTIVE_UNIFORMS) | 0;
              let mx = 0;
              for (let i = 0; i < n; i++) {
                const info = gl.getActiveUniform(pr.obj, i);
                if (info && info.name.length + 1 > mx) mx = info.name.length + 1;
              }
              val = mx;
            } else {
              const res = gl.getProgramParameter(pr.obj, pname);
              val = typeof res === 'boolean' ? (res ? 1 : 0) : (res | 0);
            }
          }
          if (respDv) { this._writeI32(respU8, respDv, 0, val); respLen = 4; }
          break;
        }
        case 114: { // GET_PROGRAM_INFO_LOG
          const pr = this.programs.get(dv.getUint32(p, true));
          const logBytes = textEnc.encode(pr ? (gl.getProgramInfoLog(pr.obj) || '') : '');
          if (respDv) {
            const copy = Math.min(logBytes.byteLength, respU8.byteLength - 4);
            this._writeU32(respU8, respDv, 0, copy);
            if (copy > 0) respU8.set(logBytes.subarray(0, copy), 4);
            respLen = 4 + copy;
          }
          break;
        }
        case 115: { // GET_ATTRIB_LOCATION
          const pr = this.programs.get(dv.getUint32(p, true));
          const nlen = dv.getUint32(p + 4, true);
          const name = textDec.decode(cmdU8.subarray(p + 8, p + 8 + nlen));
          const loc = pr ? gl.getAttribLocation(pr.obj, name) : -1;
          if (respDv) { this._writeI32(respU8, respDv, 0, loc); respLen = 4; }
          break;
        }
        case 116: { // GET_UNIFORM_LOCATION
          const progId = dv.getUint32(p, true);
          const nlen = dv.getUint32(p + 4, true);
          const name = textDec.decode(cmdU8.subarray(p + 8, p + 8 + nlen));
          const loc = this._getUniformLocationId(progId, name);
          if (respDv) { this._writeI32(respU8, respDv, 0, loc); respLen = 4; }
          break;
        }
        case 117: // GET_ACTIVE_ATTRIB
        case 118: { // GET_ACTIVE_UNIFORM
          const pr = this.programs.get(dv.getUint32(p, true));
          const idx = dv.getUint32(p + 4, true);
          const info = pr
            ? (op === 117 ? gl.getActiveAttrib(pr.obj, idx) : gl.getActiveUniform(pr.obj, idx))
            : null;
          if (respDv) {
            if (info) {
              const nb = textEnc.encode(info.name);
              const copy = Math.min(nb.byteLength, respU8.byteLength - 12);
              this._writeI32(respU8, respDv, 0, info.size);
              this._writeU32(respU8, respDv, 4, info.type);
              this._writeU32(respU8, respDv, 8, copy);
              if (copy > 0) respU8.set(nb.subarray(0, copy), 12);
              respLen = 12 + copy;
            } else {
              this._writeI32(respU8, respDv, 0, 0);
              this._writeU32(respU8, respDv, 4, 0);
              this._writeU32(respU8, respDv, 8, 0);
              respLen = 12;
            }
          }
          break;
        }
        case 119: { // CHECK_FRAMEBUFFER_STATUS
          const st = gl.checkFramebufferStatus(dv.getUint32(p, true));
          if (respDv) { this._writeU32(respU8, respDv, 0, st); respLen = 4; }
          break;
        }
        case 120: { // GET_RENDERBUFFER_PARAMIV
          const val = gl.getRenderbufferParameter(dv.getUint32(p, true), dv.getUint32(p + 4, true)) | 0;
          if (respDv) { this._writeI32(respU8, respDv, 0, val); respLen = 4; }
          break;
        }
        case 121: { // READ_PIXELS
          const x = dv.getInt32(p, true);
          const y = dv.getInt32(p + 4, true);
          const w = dv.getInt32(p + 8, true);
          const h = dv.getInt32(p + 12, true);
          const fmt = dv.getUint32(p + 16, true);
          const type = dv.getUint32(p + 20, true);
          if (respDv && w > 0 && h > 0) {
            const avail = respU8.byteLength - 4;
            const dst = respU8.subarray(4, 4 + avail);
            const need = w * h * 4;
            if (need <= avail) {
              gl.readPixels(x, y, w, h, fmt, type, dst.subarray(0, need));
              this._writeU32(respU8, respDv, 0, need);
              respLen = 4 + need;
            } else {
              this._writeU32(respU8, respDv, 0, 0);
              respLen = 4;
            }
          }
          break;
        }
        case 122: // GET_UNIFORM_FV
        case 123: { // GET_UNIFORM_IV
          const pr = this.programs.get(dv.getUint32(p, true));
          const locId = dv.getInt32(p + 4, true);
          const loc = pr ? pr.locs[locId] : null;
          if (respDv) {
            const val = (pr && loc) ? gl.getUniform(pr.obj, loc) : null;
            if (val === null || val === undefined) {
              this._writeU32(respU8, respDv, 0, 0);
              respLen = 4;
            } else {
              const arr = (typeof val === 'number' || typeof val === 'boolean') ? [Number(val)] : Array.from(val);
              const cnt = Math.min(arr.length, 16);
              this._writeU32(respU8, respDv, 0, cnt);
              for (let i = 0; i < cnt; i++) {
                if (op === 122) this._writeF32(respU8, respDv, 4 + i * 4, arr[i]);
                else this._writeI32(respU8, respDv, 4 + i * 4, arr[i] | 0);
              }
              respLen = 4 + cnt * 4;
            }
          }
          break;
        }
        default:
          break;
      }

      pos += total;
    }

    return respLen;
  }
}
