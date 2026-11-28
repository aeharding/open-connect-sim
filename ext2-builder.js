// SPDX-License-Identifier: AGPL-3.0-or-later
// Pure-JS ext2 (rev 1, 4 KiB blocks) disk image builder for on-demand block rootfs.
// Produces e2fsck-clean ext2 images that mount directly via Linux ext2.ko (/dev/mmcblk0).

const BLOCK_SIZE = 4096;
const INODE_SIZE = 128;
const BLOCKS_PER_GROUP = 32768; // 128 MiB per block group
const INODES_PER_GROUP = 8192;  // 256 inode-table blocks per group
const INODE_TABLE_BLOCKS = (INODES_PER_GROUP * INODE_SIZE) / BLOCK_SIZE; // 256

const FT_REG = 1;
const FT_DIR = 2;
const FT_SYMLINK = 7;

const textEnc = new TextEncoder();

export class Ext2Builder {
  constructor(totalMiB = 320) {
    const minBlocks = Math.ceil((totalMiB * 1024 * 1024) / BLOCK_SIZE);
    this.numGroups = Math.max(1, Math.ceil(minBlocks / BLOCKS_PER_GROUP));
    this.totalBlocks = this.numGroups * BLOCKS_PER_GROUP;
    this.totalInodes = this.numGroups * INODES_PER_GROUP;

    // Back the image with fixed 16 MiB slabs (4096 blocks/slab) so we avoid huge single allocations
    this.blocksPerSlab = 4096; // 16 MiB
    this.slabCount = Math.ceil(this.totalBlocks / this.blocksPerSlab);
    this.slabs = new Array(this.slabCount);
    for (let i = 0; i < this.slabCount; i++) {
      const blocks = Math.min(this.blocksPerSlab, this.totalBlocks - i * this.blocksPerSlab);
      this.slabs[i] = new Uint8Array(blocks * BLOCK_SIZE);
    }

    // Per-group metadata layout & free counters
    this.groups = [];
    this.freeBlocksTotal = 0;
    this.freeInodesTotal = 0;
    for (let g = 0; g < this.numGroups; g++) {
      const base = g * BLOCKS_PER_GROUP;
      const metaStart = base + 2; // block base+0 = (backup) sb, base+1 = (backup) GDT
      const blockBitmap = metaStart;
      const inodeBitmap = metaStart + 1;
      const inodeTable = metaStart + 2;
      const dataStart = inodeTable + INODE_TABLE_BLOCKS;
      const usedMeta = dataStart - base;
      const freeBlocks = BLOCKS_PER_GROUP - usedMeta;
      const freeInodes = g === 0 ? (INODES_PER_GROUP - 10) : INODES_PER_GROUP;
      this.groups.push({
        base,
        blockBitmap,
        inodeBitmap,
        inodeTable,
        nextBlock: dataStart,
        endBlock: base + BLOCKS_PER_GROUP,
        nextInodeOffset: g === 0 ? 10 : 0, // 0-based within group (inodes 1..10 reserved in group 0)
        freeBlocks,
        freeInodes,
        usedDirs: 0,
      });
      this.freeBlocksTotal += freeBlocks;
      this.freeInodesTotal += freeInodes;

      // Mark metadata blocks as used in block bitmap
      for (let b = 0; b < usedMeta; b++) {
        this._setBit(blockBitmap, b);
      }
      // Pad unused tail bytes of inode bitmap with 0xFF (required by ext2/e2fsck)
      this._blockView(inodeBitmap).fill(0xff, INODES_PER_GROUP >>> 3);
      // Mark reserved inodes 1..10 as used in group 0 inode bitmap
      if (g === 0) {
        for (let idx = 0; idx < 10; idx++) {
          this._setBit(inodeBitmap, idx);
        }
      }
    }

    // In-memory directory tree (root = inode 2)
    this.root = {
      ino: 2,
      mode: 0o040755,
      uid: 0,
      gid: 0,
      mtime: 0,
      children: new Map(), // name -> node
      parent: null,
    };
    this.root.parent = this.root;
    this.groups[0].usedDirs = 1;
    this.allocGroupIdx = 0;
    this.inodeGroupIdx = 0;
  }

  _blockView(blockNum) {
    const slabIdx = Math.floor(blockNum / this.blocksPerSlab);
    const off = (blockNum % this.blocksPerSlab) * BLOCK_SIZE;
    return this.slabs[slabIdx].subarray(off, off + BLOCK_SIZE);
  }

  _blockDataView(blockNum) {
    const slabIdx = Math.floor(blockNum / this.blocksPerSlab);
    const off = (blockNum % this.blocksPerSlab) * BLOCK_SIZE;
    const slab = this.slabs[slabIdx];
    return new DataView(slab.buffer, slab.byteOffset + off, BLOCK_SIZE);
  }

  _setBit(bitmapBlock, bitIdx) {
    const blk = this._blockView(bitmapBlock);
    blk[bitIdx >>> 3] |= (1 << (bitIdx & 7));
  }

  _clearBit(bitmapBlock, bitIdx) {
    const blk = this._blockView(bitmapBlock);
    blk[bitIdx >>> 3] &= ~(1 << (bitIdx & 7));
  }

  _freeBlock(blk) {
    if (!blk || blk >= this.totalBlocks) return;
    const gIdx = Math.floor(blk / BLOCKS_PER_GROUP);
    const g = this.groups[gIdx];
    this._clearBit(g.blockBitmap, blk - g.base);
    g.freeBlocks++;
    this.freeBlocksTotal++;
  }

  _freeInodeAndData(node) {
    if (!node || node.type === FT_DIR) return;
    const { dv, u8 } = this._inodeDataView(node.ino);
    const iBlocks = dv.getUint32(28, true);
    if (iBlocks > 0) {
      const ptrsPerBlock = BLOCK_SIZE / 4;
      for (let i = 0; i < 12; i++) {
        const b = dv.getUint32(40 + i * 4, true);
        if (b) this._freeBlock(b);
      }
      const indBlk = dv.getUint32(40 + 12 * 4, true);
      if (indBlk) {
        const idv = this._blockDataView(indBlk);
        for (let i = 0; i < ptrsPerBlock; i++) {
          const b = idv.getUint32(i * 4, true);
          if (b) this._freeBlock(b);
        }
        this._freeBlock(indBlk);
      }
      const dindBlk = dv.getUint32(40 + 13 * 4, true);
      if (dindBlk) {
        const ddv = this._blockDataView(dindBlk);
        for (let i = 0; i < ptrsPerBlock; i++) {
          const l2Blk = ddv.getUint32(i * 4, true);
          if (!l2Blk) continue;
          const l2dv = this._blockDataView(l2Blk);
          for (let j = 0; j < ptrsPerBlock; j++) {
            const b = l2dv.getUint32(j * 4, true);
            if (b) this._freeBlock(b);
          }
          this._freeBlock(l2Blk);
        }
        this._freeBlock(dindBlk);
      }
    }
    u8.fill(0);
    const zeroIdx = node.ino - 1;
    const gIdx = Math.floor(zeroIdx / INODES_PER_GROUP);
    const localIdx = zeroIdx % INODES_PER_GROUP;
    const g = this.groups[gIdx];
    this._clearBit(g.inodeBitmap, localIdx);
    g.freeInodes++;
    this.freeInodesTotal++;
  }

  _allocBlock() {
    while (this.allocGroupIdx < this.numGroups) {
      const g = this.groups[this.allocGroupIdx];
      if (g.nextBlock < g.endBlock) {
        const blk = g.nextBlock++;
        g.freeBlocks--;
        this.freeBlocksTotal--;
        this._setBit(g.blockBitmap, blk - g.base);
        return blk;
      }
      this.allocGroupIdx++;
    }
    throw new Error('Ext2Builder: out of disk blocks');
  }

  _allocInode(isDir = false) {
    while (this.inodeGroupIdx < this.numGroups) {
      const g = this.groups[this.inodeGroupIdx];
      if (g.nextInodeOffset < INODES_PER_GROUP) {
        const idx = g.nextInodeOffset++;
        g.freeInodes--;
        this.freeInodesTotal--;
        if (isDir) g.usedDirs++;
        this._setBit(g.inodeBitmap, idx);
        return this.inodeGroupIdx * INODES_PER_GROUP + idx + 1;
      }
      this.inodeGroupIdx++;
    }
    throw new Error('Ext2Builder: out of inodes');
  }

  _inodeDataView(ino) {
    const zeroIdx = ino - 1;
    const gIdx = Math.floor(zeroIdx / INODES_PER_GROUP);
    const localIdx = zeroIdx % INODES_PER_GROUP;
    const g = this.groups[gIdx];
    const blk = g.inodeTable + Math.floor((localIdx * INODE_SIZE) / BLOCK_SIZE);
    const offInBlk = (localIdx * INODE_SIZE) % BLOCK_SIZE;
    const slabIdx = Math.floor(blk / this.blocksPerSlab);
    const slabOff = (blk % this.blocksPerSlab) * BLOCK_SIZE + offInBlk;
    const slab = this.slabs[slabIdx];
    return {
      dv: new DataView(slab.buffer, slab.byteOffset + slabOff, INODE_SIZE),
      u8: slab.subarray(slabOff, slabOff + INODE_SIZE),
    };
  }

  _writeFileData(ino, dataBytes) {
    const size = dataBytes.byteLength;
    const numBlocks = Math.ceil(size / BLOCK_SIZE);
    const dataBlocks = new Uint32Array(numBlocks);
    for (let i = 0; i < numBlocks; i++) {
      const blk = this._allocBlock();
      dataBlocks[i] = blk;
      const start = i * BLOCK_SIZE;
      const end = Math.min(size, start + BLOCK_SIZE);
      this._blockView(blk).set(dataBytes.subarray(start, end), 0);
    }

    const { dv } = this._inodeDataView(ino);
    let totalAllocBlocks = numBlocks;

    // 12 direct blocks (48 KiB)
    const directCount = Math.min(numBlocks, 12);
    for (let i = 0; i < directCount; i++) {
      dv.setUint32(40 + i * 4, dataBlocks[i], true);
    }

    let pos = 12;
    const ptrsPerBlock = BLOCK_SIZE / 4; // 1024

    // Single indirect (up to 1024 blocks = 4 MiB)
    if (pos < numBlocks) {
      const indBlk = this._allocBlock();
      totalAllocBlocks++;
      dv.setUint32(40 + 12 * 4, indBlk, true);
      const idv = this._blockDataView(indBlk);
      const count = Math.min(numBlocks - pos, ptrsPerBlock);
      for (let i = 0; i < count; i++) {
        idv.setUint32(i * 4, dataBlocks[pos++], true);
      }
    }

    // Double indirect (up to 1024*1024 blocks = 4 GiB)
    if (pos < numBlocks) {
      const dindBlk = this._allocBlock();
      totalAllocBlocks++;
      dv.setUint32(40 + 13 * 4, dindBlk, true);
      const ddv = this._blockDataView(dindBlk);
      let l1Idx = 0;
      while (pos < numBlocks) {
        const l2Blk = this._allocBlock();
        totalAllocBlocks++;
        ddv.setUint32(l1Idx * 4, l2Blk, true);
        l1Idx++;
        const l2dv = this._blockDataView(l2Blk);
        const count = Math.min(numBlocks - pos, ptrsPerBlock);
        for (let i = 0; i < count; i++) {
          l2dv.setUint32(i * 4, dataBlocks[pos++], true);
        }
      }
    }

    return totalAllocBlocks;
  }

  _writeInodeHeader(ino, mode, uid, gid, size, mtime, linksCount, allocBlocks4k) {
    const { dv } = this._inodeDataView(ino);
    dv.setUint16(0, mode & 0xffff, true);
    dv.setUint16(2, uid & 0xffff, true);
    dv.setUint32(4, size >>> 0, true);
    dv.setUint32(8, mtime >>> 0, true);  // atime
    dv.setUint32(12, mtime >>> 0, true); // ctime
    dv.setUint32(16, mtime >>> 0, true); // mtime
    dv.setUint32(20, 0, true);           // dtime
    dv.setUint16(24, gid & 0xffff, true);
    dv.setUint16(26, linksCount & 0xffff, true);
    dv.setUint32(28, (allocBlocks4k * (BLOCK_SIZE / 512)) >>> 0, true); // i_blocks in 512B sectors
    dv.setUint32(32, 0, true);           // i_flags
  }

  _ensureDir(parts) {
    let cur = this.root;
    for (let i = 0; i < parts.length; i++) {
      const seg = parts[i];
      if (!seg || seg === '.') continue;
      let next = cur.children.get(seg);
      if (!next) {
        next = {
          ino: this._allocInode(true),
          type: FT_DIR,
          mode: 0o040755,
          uid: 0,
          gid: 0,
          mtime: 0,
          children: new Map(),
          parent: cur,
        };
        cur.children.set(seg, next);
      } else if (next.type !== FT_DIR) {
        // Replace non-dir if an overlay overwrites a path
        this._freeInodeAndData(next);
        next = {
          ino: this._allocInode(true),
          type: FT_DIR,
          mode: 0o040755,
          uid: 0,
          gid: 0,
          mtime: 0,
          children: new Map(),
          parent: cur,
        };
        cur.children.set(seg, next);
      }
      cur = next;
    }
    return cur;
  }

  addDir(relPath, mode = 0o755, uid = 0, gid = 0, mtime = 0) {
    const parts = relPath.split('/').filter(Boolean);
    if (parts.length === 0) return;
    const node = this._ensureDir(parts);
    node.mode = 0o040000 | (mode & 0o7777);
    node.uid = uid;
    node.gid = gid;
    node.mtime = mtime;
  }

  addFile(relPath, dataBytes, mode = 0o644, uid = 0, gid = 0, mtime = 0) {
    const parts = relPath.split('/').filter(Boolean);
    if (parts.length === 0) return;
    const name = parts.pop();
    const parent = this._ensureDir(parts);
    const prev = parent.children.get(name);
    if (prev) this._freeInodeAndData(prev);
    const ino = this._allocInode(false);
    const allocBlocks = dataBytes && dataBytes.byteLength > 0 ? this._writeFileData(ino, dataBytes) : 0;
    this._writeInodeHeader(ino, 0o100000 | (mode & 0o7777), uid, gid, dataBytes ? dataBytes.byteLength : 0, mtime, 1, allocBlocks);
    parent.children.set(name, { ino, type: FT_REG });
  }

  addSymlink(relPath, target, uid = 0, gid = 0, mtime = 0) {
    const parts = relPath.split('/').filter(Boolean);
    if (parts.length === 0) return;
    const name = parts.pop();
    const parent = this._ensureDir(parts);
    const prev = parent.children.get(name);
    if (prev) this._freeInodeAndData(prev);
    const ino = this._allocInode(false);
    const targetBytes = textEnc.encode(target);
    let allocBlocks = 0;
    if (targetBytes.byteLength <= 60) {
      const { u8 } = this._inodeDataView(ino);
      u8.set(targetBytes, 40);
    } else {
      allocBlocks = this._writeFileData(ino, targetBytes);
    }
    this._writeInodeHeader(ino, 0o120777, uid, gid, targetBytes.byteLength, mtime, 1, allocBlocks);
    parent.children.set(name, { ino, type: FT_SYMLINK });
  }

  _serializeDir(dirNode) {
    const entries = [
      { name: '.', ino: dirNode.ino, type: FT_DIR },
      { name: '..', ino: dirNode.parent.ino, type: FT_DIR },
    ];
    let subDirCount = 0;
    for (const [name, child] of dirNode.children.entries()) {
      entries.push({ name, ino: child.ino, type: child.type });
      if (child.type === FT_DIR) subDirCount++;
    }

    // Pack directory entries into 4 KiB blocks (entries never cross block boundaries)
    const dirBlocks = [];
    let curBuf = new Uint8Array(BLOCK_SIZE);
    let curDv = new DataView(curBuf.buffer);
    let pos = 0;
    let prevPos = -1;

    for (let i = 0; i < entries.length; i++) {
      const e = entries[i];
      const nameBytes = textEnc.encode(e.name);
      const recMin = (8 + nameBytes.length + 3) & ~3;
      if (pos + recMin > BLOCK_SIZE) {
        // Extend previous record to end of block
        curDv.setUint16(prevPos + 4, BLOCK_SIZE - prevPos, true);
        dirBlocks.push(curBuf);
        curBuf = new Uint8Array(BLOCK_SIZE);
        curDv = new DataView(curBuf.buffer);
        pos = 0;
        prevPos = -1;
      }
      curDv.setUint32(pos, e.ino, true);
      curDv.setUint16(pos + 4, recMin, true);
      curBuf[pos + 6] = nameBytes.length;
      curBuf[pos + 7] = e.type;
      curBuf.set(nameBytes, pos + 8);
      prevPos = pos;
      pos += recMin;
    }
    if (prevPos >= 0) {
      curDv.setUint16(prevPos + 4, BLOCK_SIZE - prevPos, true);
      dirBlocks.push(curBuf);
    }

    // Concatenate directory blocks and write via _writeFileData
    const dirBytes = new Uint8Array(dirBlocks.length * BLOCK_SIZE);
    for (let i = 0; i < dirBlocks.length; i++) {
      dirBytes.set(dirBlocks[i], i * BLOCK_SIZE);
    }
    const allocBlocks = this._writeFileData(dirNode.ino, dirBytes);
    this._writeInodeHeader(
      dirNode.ino,
      dirNode.mode,
      dirNode.uid,
      dirNode.gid,
      dirBytes.byteLength,
      dirNode.mtime,
      2 + subDirCount,
      allocBlocks
    );

    // Recurse into child directories
    for (const child of dirNode.children.values()) {
      if (child.type === FT_DIR) {
        this._serializeDir(child);
      }
    }
  }

  finish() {
    this._serializeDir(this.root);

    // Write Superblock at byte offset 1024 in block 0
    const sbBlk = this._blockView(0);
    const sb = new DataView(sbBlk.buffer, sbBlk.byteOffset + 1024, 1024);
    sb.setUint32(0, this.totalInodes, true);       // s_inodes_count
    sb.setUint32(4, this.totalBlocks, true);       // s_blocks_count
    sb.setUint32(8, 0, true);                      // s_r_blocks_count
    sb.setUint32(12, this.freeBlocksTotal, true);  // s_free_blocks_count
    sb.setUint32(16, this.freeInodesTotal, true);  // s_free_inodes_count
    sb.setUint32(20, 0, true);                     // s_first_data_block (0 for 4K)
    sb.setUint32(24, 2, true);                     // s_log_block_size (4096 = 1024 << 2)
    sb.setUint32(28, 2, true);                     // s_log_frag_size
    sb.setUint32(32, BLOCKS_PER_GROUP, true);      // s_blocks_per_group
    sb.setUint32(36, BLOCKS_PER_GROUP, true);      // s_frags_per_group
    sb.setUint32(40, INODES_PER_GROUP, true);      // s_inodes_per_group
    sb.setUint32(44, 0, true);                     // s_mtime
    sb.setUint32(48, 0, true);                     // s_wtime
    sb.setUint16(52, 0, true);                     // s_mnt_count
    sb.setUint16(54, 0xffff, true);                // s_max_mnt_count
    sb.setUint16(56, 0xef53, true);                // s_magic
    sb.setUint16(58, 1, true);                     // s_state (EXT2_VALID_FS)
    sb.setUint16(60, 1, true);                     // s_errors (CONTINUE)
    sb.setUint16(62, 0, true);                     // s_minor_rev_level
    sb.setUint32(64, 0, true);                     // s_lastcheck
    sb.setUint32(68, 0, true);                     // s_checkinterval
    sb.setUint32(72, 0, true);                     // s_creator_os (LINUX)
    sb.setUint32(76, 1, true);                     // s_rev_level (DYNAMIC_REV)
    sb.setUint16(80, 0, true);                     // s_def_resuid
    sb.setUint16(82, 0, true);                     // s_def_resgid
    sb.setUint32(84, 11, true);                    // s_first_ino
    sb.setUint16(88, INODE_SIZE, true);            // s_inode_size
    sb.setUint16(90, 0, true);                     // s_block_group_nr
    sb.setUint32(92, 0, true);                     // s_feature_compat
    sb.setUint32(96, 0x0002, true);                // s_feature_incompat (FILETYPE)
    sb.setUint32(100, 0, true);                    // s_feature_ro_compat

    // Write Group Descriptor Table at block 1
    const gdt = this._blockDataView(1);
    for (let i = 0; i < this.numGroups; i++) {
      const g = this.groups[i];
      const off = i * 32;
      gdt.setUint32(off + 0, g.blockBitmap, true);
      gdt.setUint32(off + 4, g.inodeBitmap, true);
      gdt.setUint32(off + 8, g.inodeTable, true);
      gdt.setUint16(off + 12, g.freeBlocks, true);
      gdt.setUint16(off + 14, g.freeInodes, true);
      gdt.setUint16(off + 16, g.usedDirs, true);
    }

    // Write backup Superblock (at offset 0 of block base+0) & backup GDT (block base+1) for groups > 0
    const primarySbBytes = sbBlk.subarray(1024, 2048);
    const primaryGdtBytes = this._blockView(1);
    for (let i = 1; i < this.numGroups; i++) {
      const base = this.groups[i].base;
      const bSbBlk = this._blockView(base);
      bSbBlk.set(primarySbBytes, 0);
      const bSbDv = new DataView(bSbBlk.buffer, bSbBlk.byteOffset, 1024);
      bSbDv.setUint16(90, i, true); // s_block_group_nr
      this._blockView(base + 1).set(primaryGdtBytes, 0);
    }

    return new Blob(this.slabs, { type: 'application/octet-stream' });
  }
}
