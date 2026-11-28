// SPDX-License-Identifier: AGPL-3.0-or-later
// Client-side streaming Mazda Connect .up firmware unpacker ->
//   (zImage, lean uncompressed initramfs.cpio + open-source HostGL/Mesa overlay).
// Reads only the ZIP Central Directory, kernel entry, and rootfs.tar.gz via File.slice().

const DEFAULT_UP_PASSWORDS = ['5X/9vAVhovyU2ygK'];

const PRUNE_PREFIXES = [
  'jci/nng',
  'jci/vr',
  'jci/vui',
  'jci/bteca',
  'jci/fonts/JP',
  'jci/fonts/CHN',
  'jci/fonts/navi',
  'jci/sxms',
  'jci/gracenote',
  'jci/vbs',
  'jci/radio',
  'jci/cdrp',
  'jci/carplay',
  'jci/dsp',
  'jci/ira',
  'jci/jvmm',
  'jci/nms',
  'jci/msg',
  'jci/am/48KStereo-1KLeft-2KRight.wav',
  'jci/lib/libve.so',
  'jci/lib/libvocon3200_asr.so',
  'jci/lib/libvocon3200_pron.so',
  'jci/lib/libvoconservice.so',
  'jci/lib/libbluego.so',
  'jci/lib/libjciira_core.so',
  'jci/lib/libjcistitcherservice.so',
  'jci/opera/DEMO',
  'jci/gui/common/images/intro',
  'usr/lib/gstreamer-0.10',
  'usr/lib/imx-mm',
  'usr/lib/libavcodec.so.54.86.100',
  'usr/lib/libavformat.so.54.59.106',
  'usr/lib/libCLC.so',
  'usr/lib/librace_interface.so',
  'usr/lib/libvorbisenc.so.2.0.9',
  'usr/lib/libopus.so.0.5.1',
  'usr/lib/libsamplerate.so.0.1.7',
  'usr/lib/libprotoc.so.7.0.0',
  'usr/share/i18n',
  'usr/share/locale',
  'usr/share/zoneinfo',
  'usr/share/doc',
  'usr/share/man',
  'usr/share/sounds',
];

const WLXS_SHA256 = '36c5ea2425ce4f3a018dc4c84fa457ca9865e28b12bc71a1fffd3eb325eefb89';
const WLXS_SIZE = 36808;
const WLXS_PATCHES = [
  [0x2bc0, 0xe3a0103c, 0xe3a01048],
  [0x3e60, 0xe3a0103c, 0xe3a01048],
  [0x40a8, 0xe3a0103c, 0xe3a01048],
  [0x3200, 0xe1a02004, 0xe2862020],
  [0x4340, 0xe1a02006, 0xe284203c],
  [0x3558, 0xe594101c, 0xe594103c],
  [0x3984, 0xe594101c, 0xe594103c],
];

const CRC_TABLE = (() => {
  const t = new Uint32Array(256);
  for (let i = 0; i < 256; i++) {
    let c = i;
    for (let k = 0; k < 8; k++) {
      c = (c & 1) ? (0xedb88320 ^ (c >>> 1)) : (c >>> 1);
    }
    t[i] = c >>> 0;
  }
  return t;
})();

const textDec = new TextDecoder('utf-8');
const textEnc = new TextEncoder();

class ZipCrypto {
  constructor(password) {
    this.k0 = 0x12345678;
    this.k1 = 0x23456789;
    this.k2 = 0x34567890;
    const bytes = textEnc.encode(password);
    for (let i = 0; i < bytes.length; i++) {
      this.update(bytes[i]);
    }
  }
  update(b) {
    this.k0 = (CRC_TABLE[(this.k0 ^ b) & 0xff] ^ (this.k0 >>> 8)) >>> 0;
    this.k1 = (Math.imul((this.k1 + (this.k0 & 0xff)) >>> 0, 134775813) + 1) >>> 0;
    this.k2 = (CRC_TABLE[(this.k2 ^ (this.k1 >>> 24)) & 0xff] ^ (this.k2 >>> 8)) >>> 0;
  }
  decryptInPlace(buf, start = 0, end = buf.length) {
    let k0 = this.k0;
    let k1 = this.k1;
    let k2 = this.k2;
    for (let i = start; i < end; i++) {
      const temp = (k2 | 2) & 0xffff;
      const key = ((temp * (temp ^ 1)) >>> 8) & 0xff;
      const plain = buf[i] ^ key;
      buf[i] = plain;
      k0 = (CRC_TABLE[(k0 ^ plain) & 0xff] ^ (k0 >>> 8)) >>> 0;
      k1 = (Math.imul((k1 + (k0 & 0xff)) >>> 0, 134775813) + 1) >>> 0;
      k2 = (CRC_TABLE[(k2 ^ (k1 >>> 24)) & 0xff] ^ (k2 >>> 8)) >>> 0;
    }
    this.k0 = k0;
    this.k1 = k1;
    this.k2 = k2;
  }
}

async function parseZipCentralDir(file) {
  const tailLen = Math.min(file.size, 65536 + 22);
  const tailBuf = await file.slice(file.size - tailLen, file.size).arrayBuffer();
  const tv = new DataView(tailBuf);
  let eocdPos = -1;
  for (let i = tailLen - 22; i >= 0; i--) {
    if (tv.getUint32(i, true) === 0x06054b50) {
      eocdPos = i;
      break;
    }
  }
  if (eocdPos < 0) {
    throw new Error('Not a valid Mazda .up (ZIP) archive');
  }
  const cdSize = tv.getUint32(eocdPos + 12, true);
  const cdOffset = tv.getUint32(eocdPos + 16, true);
  const cdBuf = await file.slice(cdOffset, cdOffset + cdSize).arrayBuffer();
  const cv = new DataView(cdBuf);
  const cu8 = new Uint8Array(cdBuf);

  const entries = new Map();
  let off = 0;
  while (off + 46 <= cdSize) {
    if (cv.getUint32(off, true) !== 0x02014b50) break;
    const flags = cv.getUint16(off + 8, true);
    const compMethod = cv.getUint16(off + 10, true);
    const modTime = cv.getUint16(off + 12, true);
    const crc32 = cv.getUint32(off + 16, true);
    const compSize = cv.getUint32(off + 20, true);
    const uncompSize = cv.getUint32(off + 24, true);
    const nameLen = cv.getUint16(off + 28, true);
    const extraLen = cv.getUint16(off + 30, true);
    const commentLen = cv.getUint16(off + 32, true);
    const localOffset = cv.getUint32(off + 42, true);
    const name = textDec.decode(cu8.subarray(off + 46, off + 46 + nameLen));
    entries.set(name, {
      name,
      flags,
      compMethod,
      modTime,
      crc32,
      compSize,
      uncompSize,
      localOffset,
    });
    off += 46 + nameLen + extraLen + commentLen;
  }
  return entries;
}

async function getEntryDataSlice(file, entry) {
  const hdrBuf = await file.slice(entry.localOffset, entry.localOffset + 30).arrayBuffer();
  const hv = new DataView(hdrBuf);
  if (hv.getUint32(0, true) !== 0x04034b50) {
    throw new Error(`Corrupt local header for ${entry.name}`);
  }
  const nameLen = hv.getUint16(26, true);
  const extraLen = hv.getUint16(28, true);
  const dataStart = entry.localOffset + 30 + nameLen + extraLen;
  return { dataStart, dataLen: entry.compSize };
}

function checkZipCryptoHeader(entry, decHdr12) {
  const expected = (entry.flags & 0x08)
    ? ((entry.modTime >>> 8) & 0xff)
    : ((entry.crc32 >>> 24) & 0xff);
  return decHdr12[11] === expected;
}

async function gunzipBytes(u8) {
  const ds = new DecompressionStream('gzip');
  const stream = new Blob([u8]).stream().pipeThrough(ds);
  return new Uint8Array(await new Response(stream).arrayBuffer());
}

async function inflateRawBytes(u8) {
  const ds = new DecompressionStream('deflate-raw');
  const stream = new Blob([u8]).stream().pipeThrough(ds);
  return new Uint8Array(await new Response(stream).arrayBuffer());
}

async function readSmallZipEntry(file, entry, password) {
  const { dataStart, dataLen } = await getEntryDataSlice(file, entry);
  let raw = new Uint8Array(await file.slice(dataStart, dataStart + dataLen).arrayBuffer());
  if (entry.flags & 0x01) {
    if (raw.length < 12) throw new Error(`Truncated encrypted entry ${entry.name}`);
    const zc = new ZipCrypto(password);
    zc.decryptInPlace(raw, 0, 12);
    if (!checkZipCryptoHeader(entry, raw)) {
      throw new Error('Incorrect .up archive password');
    }
    zc.decryptInPlace(raw, 12, raw.length);
    raw = raw.subarray(12);
  }
  if (entry.compMethod === 8) {
    raw = await inflateRawBytes(raw);
  } else if (entry.compMethod !== 0) {
    throw new Error(`Unsupported ZIP compression method ${entry.compMethod} for ${entry.name}`);
  }
  if (entry.name.endsWith('.gz')) {
    raw = await gunzipBytes(raw);
  }
  return raw;
}

function openDecryptedGunzipStream(file, entry, password, onReadBytes) {
  return (async () => {
    const { dataStart, dataLen } = await getEntryDataSlice(file, entry);
    const encrypted = Boolean(entry.flags & 0x01);
    let zc = null;
    let hdrLeft = encrypted ? 12 : 0;
    const hdrBuf = new Uint8Array(12);
    let hdrFilled = 0;
    let totalRead = 0;

    if (encrypted) {
      zc = new ZipCrypto(password);
    }

    const decryptTransform = new TransformStream({
      transform(chunk, controller) {
        totalRead += chunk.byteLength;
        if (onReadBytes) onReadBytes(totalRead, dataLen);
        let u8 = new Uint8Array(chunk.buffer, chunk.byteOffset, chunk.byteLength);
        if (!encrypted) {
          controller.enqueue(u8);
          return;
        }
        // Copy so we can decrypt in place safely
        u8 = u8.slice();
        let pos = 0;
        if (hdrLeft > 0) {
          const take = Math.min(hdrLeft, u8.length);
          hdrBuf.set(u8.subarray(0, take), hdrFilled);
          hdrFilled += take;
          hdrLeft -= take;
          pos += take;
          if (hdrLeft === 0) {
            zc.decryptInPlace(hdrBuf, 0, 12);
            if (!checkZipCryptoHeader(entry, hdrBuf)) {
              controller.error(new Error('Incorrect .up archive password'));
              return;
            }
          }
        }
        if (pos < u8.length) {
          zc.decryptInPlace(u8, pos, u8.length);
          controller.enqueue(pos === 0 ? u8 : u8.subarray(pos));
        }
      },
    });

    let stream = file.slice(dataStart, dataStart + dataLen).stream().pipeThrough(decryptTransform);
    if (entry.compMethod === 8) {
      stream = stream.pipeThrough(new DecompressionStream('deflate-raw'));
    } else if (entry.compMethod !== 0) {
      throw new Error(`Unsupported ZIP method ${entry.compMethod} for ${entry.name}`);
    }
    if (entry.name.endsWith('.gz')) {
      stream = stream.pipeThrough(new DecompressionStream('gzip'));
    }
    return stream;
  })();
}

function extractArmZImage(buf) {
  const dv = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
  for (let off = 0; off + 0x30 <= buf.byteLength; off += 512) {
    if (dv.getUint32(off + 0x24, true) === 0x016f2818) {
      const zStart = dv.getUint32(off + 0x28, true);
      const zEnd = dv.getUint32(off + 0x2c, true);
      const len = zEnd - zStart;
      if (len > 256 * 1024 && off + len <= buf.byteLength) {
        return buf.slice(off, off + len);
      }
    }
  }
  throw new Error('Could not locate ARM zImage inside firmware kernel blob');
}

function shouldPrune(relPath) {
  for (let i = 0; i < PRUNE_PREFIXES.length; i++) {
    const p = PRUNE_PREFIXES[i];
    if (relPath === p || relPath.startsWith(p + '/')) return true;
  }
  return false;
}

async function maybePatchWlxs(bytes) {
  if (bytes.byteLength !== WLXS_SIZE) return { bytes, patched: false };
  const hashBuf = await crypto.subtle.digest('SHA-256', bytes);
  const hex = Array.from(new Uint8Array(hashBuf))
    .map((b) => b.toString(16).padStart(2, '0'))
    .join('');
  if (hex !== WLXS_SHA256) return { bytes, patched: false };
  const out = bytes.slice();
  const dv = new DataView(out.buffer, out.byteOffset, out.byteLength);
  for (const [off, oldWord, newWord] of WLXS_PATCHES) {
    if (dv.getUint32(off, true) !== oldWord) return { bytes, patched: false };
    dv.setUint32(off, newWord, true);
  }
  return { bytes: out, patched: true };
}

function patchCompositorConf(text) {
  return text
    .replace('initial-visibility = hide', 'initial-visibility = show')
    .replace(
      'input = /dev/input/filtered-keyboard0, /dev/input/filtered-mouse0, /dev/input/filtered-touchscreen0',
      'input = /dev/input/sim-kbd0, /dev/input/sim-touch0, /dev/input/filtered-keyboard0, /dev/input/filtered-mouse0, /dev/input/filtered-touchscreen0'
    );
}

function buildLeanSmConf(xmlText, operaSettleSec = 2) {
  const parser = new DOMParser();
  const doc = parser.parseFromString(xmlText, 'application/xml');
  if (doc.querySelector('parsererror')) {
    throw new Error('Failed to parse sm.conf XML from firmware');
  }
  const root = doc.documentElement;
  const smSrv = root.querySelector('sm_server');
  if (smSrv) smSrv.setAttribute('watchdog_enable', 'false');

  const svcsEl = root.querySelector('services');
  if (!svcsEl) throw new Error('sm.conf missing <services> element');
  svcsEl.setAttribute('ping_timeout', '300000');
  svcsEl.setAttribute('start_timeout', '600000');
  svcsEl.setAttribute('reset_board', 'no');

  const gate = doc.createElement('service');
  for (const [k, v] of Object.entries({
    type: 'process',
    name: 'opera_ready_gate',
    path: '/opt/cmu-lab-gl/bin/cmu-wait-opera',
    ready_flag: '/tmp/opera_ready_flag',
    autorun: 'yes',
    reset_board: 'no',
    retry_count: '0',
    exit_allowed: 'yes',
    started_after_exit_allowed: 'yes',
    args: `420 /tmp/opera_ready_flag ${operaSettleSec}`,
  })) {
    gate.setAttribute(k, v);
  }
  svcsEl.appendChild(gate);

  const svcMap = new Map();
  const childSvcs = Array.from(svcsEl.children).filter((el) => el.tagName === 'service');
  for (const el of childSvcs) {
    const name = el.getAttribute('name');
    const deps = Array.from(el.children)
      .filter((d) => d.tagName === 'dependency' && d.getAttribute('type') === 'service')
      .map((d) => d.getAttribute('value'));
    svcMap.set(name, { el, deps });
  }

  if (svcMap.has('Opera')) {
    const { el } = svcMap.get('Opera');
    Array.from(el.children).filter((d) => d.tagName === 'dependency').forEach((d) => d.remove());
    svcMap.set('Opera', { el, deps: [] });
  }

  if (svcMap.has('jciBLMSettings')) {
    const { el } = svcMap.get('jciBLMSettings');
    Array.from(el.children)
      .filter((d) => d.tagName === 'dependency' && ['audio_config', 'dsp_config'].includes(d.getAttribute('value')))
      .forEach((d) => d.remove());
    const deps = Array.from(el.children)
      .filter((d) => d.tagName === 'dependency' && d.getAttribute('type') === 'service')
      .map((d) => d.getAttribute('value'));
    svcMap.set('jciBLMSettings', { el, deps });
  }

  if (svcMap.has('jciMMUI')) {
    const { el } = svcMap.get('jciMMUI');
    Array.from(el.children)
      .filter((d) => d.tagName === 'dependency' && ['jciRadio', 'jciauxin', 'jciCD', 'jciBUCPSA'].includes(d.getAttribute('value')))
      .forEach((d) => d.remove());
    const dep = doc.createElement('dependency');
    dep.setAttribute('type', 'service');
    dep.setAttribute('value', 'opera_ready_gate');
    el.appendChild(dep);
    const deps = Array.from(el.children)
      .filter((d) => d.tagName === 'dependency' && d.getAttribute('type') === 'service')
      .map((d) => d.getAttribute('value'));
    svcMap.set('jciMMUI', { el, deps });
  }

  const keep = new Set([
    'dbus_hmi', 'dbus_service', 'lvds_service', 'vim_app',
    'tranlogo', 'opera_ready_gate', 'audio_manager',
  ]);
  const stack = ['Opera', 'jciMMUI', 'system_mazda_my14', 'jciNativegui', 'jciAppsdk', 'jciDbapi', 'jciBLMTIME'];
  while (stack.length > 0) {
    const n = stack.pop();
    if (keep.has(n) || !svcMap.has(n)) continue;
    keep.add(n);
    for (const d of svcMap.get(n).deps) stack.push(d);
  }

  for (const [name, { el }] of svcMap.entries()) {
    el.setAttribute('reset_board', 'no');
    el.setAttribute('affinity_mask', '0x03');
    if (keep.has(name) && el.getAttribute('type') === 'jci_service') {
      el.setAttribute('retry_count', '5');
    }
    if (name === 'Opera') {
      el.setAttribute('path', '/opt/cmu-lab-gl/bin/opera-lab-wrapper.sh');
    } else if (name === 'jciMMUI') {
      el.setAttribute('retry_count', '5');
    } else if (name === 'audio_manager') {
      Array.from(el.children).filter((d) => d.tagName === 'dependency').forEach((d) => d.remove());
      const dep = doc.createElement('dependency');
      dep.setAttribute('type', 'service');
      dep.setAttribute('value', 'jciMMUI');
      el.appendChild(dep);
      el.setAttribute('type', 'process');
      el.setAttribute('path', '/opt/cmu-lab-gl/bin/cmu-audio-stub.sh');
      el.setAttribute('args', '');
      el.setAttribute('autorun', 'yes');
      continue;
    } else if (name === 'system_mazda_my14') {
      el.setAttribute('args', '--lvds_timeout=300 --audio_timeout=300 --tau_timeout=300 --save_timeout=60000 --hub_type=1');
    } else if (name === 'tranlogo') {
      el.setAttribute('path', '/bin/true');
      el.setAttribute('args', '');
      el.setAttribute('autorun', 'no');
      continue;
    }
    if (!keep.has(name)) {
      el.setAttribute('autorun', 'no');
    }
  }

  return '<?xml version="1.0" encoding="UTF-8"?>\n' + new XMLSerializer().serializeToString(root);
}

// Streaming CPIO newc writer collecting fixed-size slab chunks into a Blob
class CpioWriter {
  constructor() {
    this.slabs = [];
    this.slabSize = 8 * 1024 * 1024;
    this.cur = new Uint8Array(this.slabSize);
    this.pos = 0;
    this.ino = 1;
    this.totalBytes = 0;
  }
  _flush() {
    if (this.pos > 0) {
      this.slabs.push(this.cur.subarray(0, this.pos).slice());
      this.pos = 0;
    }
  }
  writeBytes(u8) {
    let off = 0;
    while (off < u8.length) {
      const space = this.slabSize - this.pos;
      const take = Math.min(space, u8.length - off);
      this.cur.set(u8.subarray(off, off + take), this.pos);
      this.pos += take;
      this.totalBytes += take;
      off += take;
      if (this.pos === this.slabSize) {
        this.slabs.push(this.cur);
        this.cur = new Uint8Array(this.slabSize);
        this.pos = 0;
      }
    }
  }
  writeZeroes(n) {
    if (n <= 0) return;
    this.writeBytes(new Uint8Array(n));
  }
  addEntry(name, mode, uid, gid, mtime, dataBytes) {
    const nameBytes = textEnc.encode(name);
    const namesize = nameBytes.length + 1; // NUL terminated
    const filesize = dataBytes ? dataBytes.byteLength : 0;
    const isDir = (mode & 0o170000) === 0o040000;
    const hex8 = (v) => (v >>> 0).toString(16).padStart(8, '0');
    const hdr =
      '070701' +
      hex8(this.ino++) +
      hex8(mode) +
      hex8(uid) +
      hex8(gid) +
      hex8(isDir ? 2 : 1) +
      hex8(mtime) +
      hex8(filesize) +
      hex8(0) +
      hex8(0) +
      hex8(0) +
      hex8(0) +
      hex8(namesize) +
      hex8(0);
    this.writeBytes(textEnc.encode(hdr));
    this.writeBytes(nameBytes);
    this.writeZeroes(1);
    const hdrPad = (4 - ((110 + namesize) & 3)) & 3;
    if (hdrPad) this.writeZeroes(hdrPad);
    if (filesize > 0) {
      this.writeBytes(dataBytes);
      const dataPad = (4 - (filesize & 3)) & 3;
      if (dataPad) this.writeZeroes(dataPad);
    }
  }
  finish() {
    this.addEntry('TRAILER!!!', 0, 0, 0, 0, null);
    // Pad archive to 512-byte boundary so concatenated CPIO archives align cleanly
    const pad = (512 - (this.totalBytes & 511)) & 511;
    if (pad) this.writeZeroes(pad);
    this._flush();
    return this.slabs;
  }
}

function readTarStr(buf, off, len) {
  let end = off;
  const max = off + len;
  while (end < max && buf[end] !== 0) end++;
  return textDec.decode(buf.subarray(off, end));
}

function readTarOctal(buf, off, len) {
  if (buf[off] & 0x80) {
    let v = 0;
    for (let i = off + 1; i < off + len; i++) v = v * 256 + buf[i];
    return v;
  }
  const s = readTarStr(buf, off, len).trim();
  return s ? parseInt(s, 8) : 0;
}

class StreamByteReader {
  constructor(readable) {
    this.reader = readable.getReader();
    this.chunks = [];
    this.headOff = 0;
    this.avail = 0;
    this.eof = false;
  }
  async _fill(need) {
    while (this.avail < need && !this.eof) {
      const { value, done } = await this.reader.read();
      if (done) {
        this.eof = true;
        break;
      }
      if (value && value.byteLength > 0) {
        this.chunks.push(value);
        this.avail += value.byteLength;
      }
    }
  }
  async readExact(n) {
    if (n === 0) return new Uint8Array(0);
    await this._fill(n);
    if (this.avail < n) return null;
    const first = this.chunks[0];
    if (this.headOff + n <= first.byteLength) {
      const view = first.subarray(this.headOff, this.headOff + n);
      this.headOff += n;
      this.avail -= n;
      if (this.headOff === first.byteLength) {
        this.chunks.shift();
        this.headOff = 0;
      }
      return view;
    }
    const out = new Uint8Array(n);
    let pos = 0;
    while (pos < n) {
      const c = this.chunks[0];
      const rem = c.byteLength - this.headOff;
      const take = Math.min(rem, n - pos);
      out.set(c.subarray(this.headOff, this.headOff + take), pos);
      pos += take;
      this.headOff += take;
      this.avail -= take;
      if (this.headOff === c.byteLength) {
        this.chunks.shift();
        this.headOff = 0;
      }
    }
    return out;
  }
  async skip(n) {
    let rem = n;
    while (rem > 0) {
      if (this.avail === 0) {
        await this._fill(1);
        if (this.avail === 0) return;
      }
      const c = this.chunks[0];
      const left = c.byteLength - this.headOff;
      const drop = Math.min(left, rem);
      this.headOff += drop;
      this.avail -= drop;
      rem -= drop;
      if (this.headOff === c.byteLength) {
        this.chunks.shift();
        this.headOff = 0;
      }
    }
  }
}

function normalizeRelPath(raw) {
  let p = raw.replace(/^\.\/+/, '').replace(/^\/+/, '').replace(/\/+$/, '');
  return p;
}

export async function unpackMazdaUp(file, { password, onProgress } = {}) {
  const report = (pct, text) => {
    if (onProgress) onProgress(pct, text);
  };

  report(2, 'Reading .up archive index...');
  const entries = await parseZipCentralDir(file);

  // Locate manifest entries (*.ini / *.ini.gz) to find kernel and rootfs.tar.gz dynamically
  const iniEntries = Array.from(entries.values()).filter((e) =>
    e.name.endsWith('.ini') || e.name.endsWith('.ini.gz')
  );
  if (iniEntries.length === 0) {
    throw new Error('No update manifests found inside .up file');
  }

  // Pick working password
  const candidates = password ? [password] : DEFAULT_UP_PASSWORDS;
  let activePwd = '';
  if (iniEntries[0].flags & 0x01) {
    let ok = false;
    for (const cand of candidates) {
      try {
        await readSmallZipEntry(file, iniEntries[0], cand);
        activePwd = cand;
        ok = true;
        break;
      } catch (_) {}
    }
    if (!ok) {
      throw new Error('Unable to decrypt .up archive (unrecognized package password)');
    }
  }

  let kernelEntry = null;
  let rootfsEntry = null;
  for (const ini of iniEntries) {
    const raw = await readSmallZipEntry(file, ini, activePwd);
    const txt = textDec.decode(raw);
    const dir = ini.name.includes('/') ? ini.name.slice(0, ini.name.lastIndexOf('/')) : '';
    for (const line of txt.split(/\r?\n/)) {
      const m = line.match(/^\s*\d+\s*=\s*Copy\s*,\s*([^,]+)\s*,\s*([^,\r\n]+)/i);
      if (!m) continue;
      const src = m[1].trim().replace(/^"|"$/g, '');
      const dst = m[2].trim().replace(/^"|"$/g, '').toLowerCase();
      const memberCandidates = [
        dir ? `${dir}/${src}` : src,
        dir ? `${dir}/${src}.gz` : `${src}.gz`,
        src,
        `${src}.gz`,
      ];
      const hit = memberCandidates.map((c) => entries.get(c)).find(Boolean);
      if (!hit) continue;
      if (!kernelEntry && (dst.includes('cmu-linux-rootfs.bin') || dst.endsWith('zimage'))) {
        kernelEntry = hit;
      }
      if (!rootfsEntry && dst.endsWith('rootfs.tar.gz')) {
        rootfsEntry = hit;
      }
    }
  }

  if (!kernelEntry || !rootfsEntry) {
    throw new Error('Could not locate Linux kernel and rootfs.tar.gz inside this .up archive');
  }

  report(8, 'Extracting ARMv7 Linux kernel...');
  const kernelBlob = await readSmallZipEntry(file, kernelEntry, activePwd);
  const kernelBuf = extractArmZImage(kernelBlob);

  report(12, 'Fetching open-source Mesa & input overlay (~2.5 MiB)...');
  const ovResp = await fetch('./wasm/overlay.cpio.gz');
  if (!ovResp.ok) {
    throw new Error(`Failed to fetch open-source overlay (${ovResp.status})`);
  }
  const overlayCpio = new Uint8Array(
    await new Response(ovResp.body.pipeThrough(new DecompressionStream('gzip'))).arrayBuffer()
  );

  report(16, 'Streaming firmware rootfs into lean initramfs...');
  let lastReportTs = 0;
  let tarStream = await openDecryptedGunzipStream(file, rootfsEntry, activePwd, (read, total) => {
    const now = performance.now();
    if (now - lastReportTs > 200) {
      lastReportTs = now;
      const pct = 16 + Math.round((read / total) * 78);
      const mb = (read / (1024 * 1024)).toFixed(0);
      const totMb = (total / (1024 * 1024)).toFixed(0);
      report(pct, `Unpacking firmware (${mb} / ${totMb} MiB)...`);
    }
  });
  // e0000000001.dat.gz is gzip-wrapped rootfs.tar.gz (double gzip)
  tarStream = tarStream.pipeThrough(new DecompressionStream('gzip'));

  const br = new StreamByteReader(tarStream);
  const cpio = new CpioWriter();
  const seenTop = new Set();
  let nextLongName = null;
  let nextLongLink = null;
  let wlxsPatched = false;
  let sawCompositor = false;
  let sawSmConf = false;
  let fileCount = 0;

  while (true) {
    const hdr = await br.readExact(512);
    if (!hdr) break;
    let allZero = true;
    for (let i = 0; i < 512; i++) {
      if (hdr[i] !== 0) { allZero = false; break; }
    }
    if (allZero) break;

    let name = readTarStr(hdr, 0, 100);
    const mode = readTarOctal(hdr, 100, 8) & 0o7777;
    const uid = readTarOctal(hdr, 108, 8);
    const gid = readTarOctal(hdr, 116, 8);
    const size = readTarOctal(hdr, 124, 12);
    const mtime = readTarOctal(hdr, 136, 12);
    const typeFlag = String.fromCharCode(hdr[156]);
    let linkName = readTarStr(hdr, 157, 100);
    const prefix = readTarStr(hdr, 345, 155);
    if (prefix) name = `${prefix}/${name}`;

    const pad = (512 - (size & 511)) & 511;

    if (typeFlag === 'L') {
      const data = await br.readExact(size);
      if (pad) await br.skip(pad);
      nextLongName = textDec.decode(data).replace(/\0+$/, '');
      continue;
    }
    if (typeFlag === 'K') {
      const data = await br.readExact(size);
      if (pad) await br.skip(pad);
      nextLongLink = textDec.decode(data).replace(/\0+$/, '');
      continue;
    }
    if (typeFlag === 'x' || typeFlag === 'g') {
      const data = await br.readExact(size);
      if (pad) await br.skip(pad);
      if (typeFlag === 'x') {
        const pax = textDec.decode(data);
        for (const line of pax.split('\n')) {
          const sp = line.indexOf(' ');
          if (sp < 0) continue;
          const kv = line.slice(sp + 1);
          if (kv.startsWith('path=')) nextLongName = kv.slice(5);
          else if (kv.startsWith('linkpath=')) nextLongLink = kv.slice(9);
        }
      }
      continue;
    }

    if (nextLongName !== null) { name = nextLongName; nextLongName = null; }
    if (nextLongLink !== null) { linkName = nextLongLink; nextLongLink = null; }

    const rel = normalizeRelPath(name);
    if (!rel || rel === '.' || rel.includes('..') || shouldPrune(rel)) {
      if (size + pad > 0) await br.skip(size + pad);
      continue;
    }

    if (typeFlag === '5') {
      if (size + pad > 0) await br.skip(size + pad);
      seenTop.add(rel);
      cpio.addEntry(rel, 0o040000 | (mode || 0o755), uid, gid, mtime, null);
    } else if (typeFlag === '2') {
      if (size + pad > 0) await br.skip(size + pad);
      seenTop.add(rel);
      cpio.addEntry(rel, 0o120777, uid, gid, mtime, textEnc.encode(linkName));
    } else if (typeFlag === '0' || typeFlag === '\0') {
      let data = size > 0 ? await br.readExact(size) : new Uint8Array(0);
      if (pad) await br.skip(pad);

      if (rel === 'usr/lib/libwlxs-viv-output.so') {
        const res = await maybePatchWlxs(data);
        data = res.bytes;
        wlxsPatched = res.patched;
      } else if (rel === 'etc/wayland/compositor.conf') {
        data = textEnc.encode(patchCompositorConf(textDec.decode(data)));
        sawCompositor = true;
      } else if (rel === 'jci/sm/sm.conf') {
        data = textEnc.encode(buildLeanSmConf(textDec.decode(data), 2));
        sawSmConf = true;
      } else if (rel === 'jci/integration/config-mfg-bak/passwd') {
        cpio.addEntry('config-mfg', 0o040755, 0, 0, mtime, null);
        cpio.addEntry('config-mfg/passwd', 0o100644, 0, 0, mtime, data);
      } else if (rel === 'jci/integration/config-mfg-bak/fgsn.dat') {
        cpio.addEntry('config-mfg', 0o040755, 0, 0, mtime, null);
        cpio.addEntry('config-mfg/fgsn.dat', 0o100644, 0, 0, mtime, data);
      }
      cpio.addEntry(rel, 0o100000 | (mode || 0o644), uid, gid, mtime, data);
      fileCount++;
    } else {
      if (size + pad > 0) await br.skip(size + pad);
    }
  }

  if (!sawCompositor || !sawSmConf) {
    throw new Error('Archive rootfs is missing Mazda Connect HMI config files');
  }

  for (const d of ['proc', 'sys', 'dev', 'tmp', 'mnt', 'var', 'data', 'data_persist']) {
    if (!seenTop.has(d)) {
      cpio.addEntry(d, 0o040755, 0, 0, 0, null);
    }
  }
  if (wlxsPatched) {
    cpio.addEntry('etc/cmu-sim-wlxs-cpu2d', 0o100644, 0, 0, 0, textEnc.encode('1\n'));
  }

  report(96, 'Appending open-source HostGL & Mesa overlay...');
  const baseSlabs = cpio.finish();
  const initrdBlob = new Blob([...baseSlabs, overlayCpio], { type: 'application/octet-stream' });

  report(100, `Ready (${fileCount} files)`);
  return {
    kernelBuf: kernelBuf.buffer,
    initrdBlob,
    fileCount,
    wlxsPatched,
  };
}
