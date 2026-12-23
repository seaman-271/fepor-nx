// SPDX-License-Identifier: GPL-2.0-or-later
// ELF to NRO, the same layout as switch-tools' elf2nro.

const align = (n) => Math.ceil(n / 0x1000) * 0x1000;

export function elfToNro(elf, icon, nacp) {
  const v = new DataView(elf.buffer, elf.byteOffset, elf.byteLength);
  const u64 = (at) => Number(v.getBigUint64(at, true));
  if (v.getUint32(0, false) !== 0x7f454c46 || v.getUint16(18, true) !== 183) throw new Error('not an AArch64 ELF');

  const loads = [];
  for (let i = 0; i < v.getUint16(56, true); i++) {
    const at = u64(32) + i * v.getUint16(54, true);
    if (v.getUint32(at, true) !== 1) continue; // PT_LOAD
    loads.push({ offset: u64(at + 8), address: u64(at + 16), filesz: u64(at + 32), memsz: u64(at + 40) });
  }
  if (loads.length !== 3) throw new Error(`expected 3 loadable segments, found ${loads.length}`);

  let size = 0;
  for (const s of loads) {
    if (s.address !== size) throw new Error('the program segments are not contiguous');
    size += align(s.filesz);
  }
  const data = loads[2];
  const bss = Math.max(0, align(data.memsz - align(data.filesz)));

  const assets = 0x38;
  const out = new Uint8Array(size + assets + icon.length + nacp.length);
  const o = new DataView(out.buffer);
  for (const s of loads) out.set(elf.subarray(s.offset, s.offset + s.filesz), s.address);

  // NroHeader, after the 16-byte start block that crt0 provides
  out.fill(0, 0x10, 0x80);
  out.set([0x4e, 0x52, 0x4f, 0x30], 0x10); // NRO0
  o.setUint32(0x18, size, true);
  loads.forEach((s, i) => {
    o.setUint32(0x20 + 8 * i, s.address, true);
    o.setUint32(0x24 + 8 * i, align(s.filesz), true);
  });
  o.setUint32(0x38, bss, true);
  for (let i = 0; i < v.getUint16(60, true); i++) {
    const at = u64(40) + i * v.getUint16(58, true);
    if (v.getUint32(at + 4, true) !== 7) continue; // SHT_NOTE
    const note = u64(at + 24);
    if (v.getUint32(note, true) === 4 && v.getUint32(note + 8, true) === 3) {
      const length = Math.min(0x20, v.getUint32(note + 4, true));
      out.set(elf.subarray(note + 16, note + 16 + length), 0x40);
    }
  }

  // AssetHeader: icon and nacp
  out.set([0x41, 0x53, 0x45, 0x54], size); // ASET
  o.setBigUint64(size + 8, BigInt(assets), true);
  o.setBigUint64(size + 16, BigInt(icon.length), true);
  o.setBigUint64(size + 24, BigInt(assets + icon.length), true);
  o.setBigUint64(size + 32, BigInt(nacp.length), true);
  out.set(icon, size + assets);
  out.set(nacp, size + assets + icon.length);
  return out;
}
