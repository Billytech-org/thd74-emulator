// SPDX-License-Identifier: GPL-2.0-or-later
// TH-D74 / TH-D75 updater importer for the web emulator: plain JS, no network, runs in the visitor's browser (or Node).
//
//   const r = await importUpdater(arrayBufferOrFile, {progress: (step, fraction) => ...})
//   -> {model: 'TH-D74'|'TH-D75', version: 'V1.11'|'V1.03', kind: 'stock'|'frank'|'modified', image: Uint8Array(32 MiB), ...}
//
// Accepts Kenwood's updater .exe, or the .zip it is downloaded in. Nothing from Kenwood is in this file: it decodes the
// updater the visitor brings (the same rules as tools/thd74_import.py) and compares it with SHA-256 hashes of the stock
// segments (hashes only: nothing of the firmware can be rebuilt from them). Errors are thrown as Error objects whose
// message is a sentence for the visitor.
//
// The inflate() below is the one of the TS-2000 web emulator (same authors, MIT), unchanged in behaviour.
const THD7X_IMPORT = (() => {
'use strict';
const FLASH_BASE = 0x60000000, FLASH_SIZE = 32 << 20, UPDATE_FIRST = 0x200000;
const FW = 0x60200000, IMG = 0x60600000, DSP = 0x60E00000, DATA = 0x61000000, FONT = 0x61500000, VOICE = 0x61600000;
const CHK = 0x60200062, BANNER = 0x60200040;
const NAMES = { [FW]: 'FIRMWARE (ARM program)', [IMG]: 'IMAGE DATA (pictures)', [DSP]: 'DSP program', [DATA]: 'DATA',
  [FONT]: 'FONT DATA', [VOICE]: 'VOICE DATA', [CHK]: 'check bytes', [BANNER]: 'final banner' };
const FW_HEADER = 0x100, BLOCK = 0x1000, BLOCK_HEX = 16, FW_SITES_MAX = 256, IMG_SPLASH = 592;
const PNG_SIG = [0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A];

// The radios. layout: [SA, ET, DL, CL, EL] of every segment in stream order (as the updaters carry them).
const MODELS = {
  'TH-D74': {
    mark: 'TH-D74 Firmware Updater', version: 'V1.11', header: 'EX-4409 Firmware',
    layout: [[FW, 6, 0x280000, 0x280000, 0x280000], [IMG, 1, 0x58000, 0x60000, 0x60000], [DSP, 3, 0x100000, 0x100000, 0x100000],
      [DATA, 5, 0x200000, 0x200000, 0x200000], [FONT, 2, 0xB8000, 0xC0000, 0xC0000], [CHK, 0, 2, 0, 0], [BANNER, 0, 0x20, 0, 0]],
    fixed: [DATA, FONT],           // segments FrankenVerter never changes
    // FrankenVerter's windows on the D74 (its tools/fvseg.py, armpatch.py: addresses only)
    fwCodeSpace: [0xC016E000, 0xC016E000 + 0x112000],
    dspPieces: [[0x00000, 0x40000, 0x11800000], [0x40000, 0x20000, 0x80000000], [0x60000, 0xA0000, 0xC2000000]],
    dspStubs: [[0x118077E0, 0x20], [0x8000BE80, 0x20], [0x1181FB60, 0x20], [0x11815120, 0x20], [0x1181FC60, 0x20],
      [0x8000D0FC, 4], [0x8000D108, 4], [0x8000D180, 4], [0x8000D27C, 4]],
    dspModule: [0xC2025AA0, 0xC209FFE0],
    // tools/thd74_import.py STOCK_REF / STOCK_ASSEMBLED
    assembled: '4b408da9eba6b40a376ae407604d8706fe054d39527945758d90185070115e45',
    ref: {
      seg: { [FW]: '6f742b8e6d5fb12235bb3d17febfa065fd14edb3a5c941c92befc5f1e9375a8a',
        [IMG]: '227c330acac2cf8476c105bfd292069530f7faa495f7d88408738c535535dbdf',
        [DSP]: 'de1e377a2267b7ec2a0da24c275cc74a5b2ba0fdd46c884edd64e6e6c1ae0844',
        [DATA]: 'f89aedbc41cbee899193ea9cecab7c1e0c662aeb546c8fd1a03480e7144d2edf',
        [FONT]: 'a9b82e2e54887926f768512d2c8e2a0a0ace032e79927211e8b6f7d4ecceed4c' },
      bannerWith: DATA,
      banner: '82d91e30d1fd43327fbac13d95c0b754525bc37eadcb02ccf96a464727c4ffb2',
      fwHeader: 'b1731b01841c5d17eaaa4d482ccb18b72fc94d992e1f2ea265f5324c6464bd41',
      fwBlocks: null,              // filled from FW_BLOCKS_D74 below
      dspMasked: '9be289bd18cdaabcd64722a9d8212fb7044dab6de52d68850cbddc4ae032ff7d',
      imgMasked: 'daa611cc3066d51de3970b642bcfee2622ba5a09529402bfb2b2b8b17ed33564',
      splashSize: [240, 180],
    },
  },
  'TH-D75': {
    mark: 'TH-D75 Firmware Updater', version: 'V1.03', header: 'EX-5210 Firmware',
    layout: [[FW, 6, 0x280000, 0x280000, 0x280000], [IMG, 1, 0x58000, 0x60000, 0x60000], [DSP, 3, 0x100000, 0x100000, 0x100000],
      [VOICE, 22, 0xA00000, 0xA00000, 0xA00000], [FONT, 2, 0xB8000, 0xC0000, 0xC0000], [CHK, 0, 2, 0, 0], [BANNER, 0, 0x20, 0, 0]],
    fixed: [VOICE, FONT],
    // FrankenVerter's D75 windows are not pinned down here yet: a D75 image that is not stock is "frank" when only
    // FIRMWARE (header kept), DSP and IMAGE DATA differ, else "modified"
    assembled: null,               // D75_REF below
    ref: null,
  },
};
// per-4 KiB-block hashes of the stock D74 V1.11 FIRMWARE code area (tools/thd74_import.py STOCK_REF["fw_blocks"])
const FW_BLOCKS_D74 =
  'a92d25c478c8663ba540799e5549617f15310d8b806f230901958259d56a569b4eff2b17100f57f3dca6a87dbafe2a99' +
  '2aaeb52dbdfbb447895fe39ec41297a9fa68999df029dba404fc57d4bf10e8360ab698e5deab6710e508ce5b5c8f0050' +
  'ec2379c2416107872373cc9be18f4c1fd24e0c82fe57b97ab5e3aa5d3e5e33212460094e612f87f7618d0844654014c3' +
  'd475a2aac933fa416ebf367aee9bfffd84db4cc9a3f66449cf55fecca1a78b5c12b2776e2e4d5c68c81183d81491af8d' +
  'c831431c0a567be53d247f8041f000035926d5ad9786445b559f81d453cccbd1292c91b232e6e37634c71a17988483a7' +
  '90f9016728d17fe0a9ccc3ba1c95d0bc561498154d249abe866f8aa4e0c2adab98eceeeea2bca366360f114eb128d979' +
  '848e0513ecb09a27cf26632705fd937c76ab7ee822b9dce0b9988e5d1262c02a595afad3070443f2b4012143e0f05984' +
  'a380f560356cb4540b553d85c01793e4aae56ca8a10d5d9b4b8c9d41102cd56de7d446fb2abf1ab0228ddd8798620789' +
  '268933e59a78f55193c032d4a32d5cfe9bae96280663bf11b040b7e73ef6909742565180d86ef662f158ec61d847a193' +
  '1523bca0ff228da82ca6f8e8a02405754ca221f66e245c54891d8c5565b0a6a846edb0bc992612f319d9076acaf16924' +
  '05a14d1892411380bdf083ab2a721abd3d577f946ca12419a830618e8c1f0235c1d694b10910cc8cdcc9797e383629d2' +
  'ce0fd91f333407fdcac8ff53f7d3e6e98a2884afc7e06b206da4fd7826893c6c547291ff278ab3e5ae5e769947b79f6f' +
  '8c0f7ac969e11e1d737d01894f54992df0777b7203bd5f32f64c3b764991da862755d42301b1c6d8ff8234bf6c221a3a' +
  '36d8a66cd25d984dac3f8d21d0ce26b523dcb152e86e87878879cab1e601c8c017636506eab067bf51c914994b340daa' +
  'efcf1607df971787db34eba03e7390e68f202386df4a0b2f2f24440fd134520eb79cb6361f22a9ca5093c2f85ac7d1c0' +
  'f9bfe47c9cb86db3538eb35d83d99ff3d89e267fac94c578ff151e72870bb1f67b551a4f0d1de04fc966bc84867a933f' +
  'd220e9b49840a40beca30dfe8a449b699160fe28e9ac9f37aeff7a1d3824cf3fa7dd4dbfafaea03b74d5ebc71c2d9222' +
  '25524d824d035f81bb362650ce7dae676d3d096b84f139ecf0d26215fb090986b77ad6773dc242897cd6345a01281044' +
  'b1e23d71f04295454b3bbf3ddd4b565a27733b81780f4225a97a72d2f1c3e5afed5f2152df4d2ac773f1b70606ed3a4b' +
  'd05f048f6ee5935aa1d67fce72bb42df4323a38f7cd478cc7495adec8ddf5ad6fafcbe157f1e4dc5ee4763be9441a652' +
  '1f06a2520193e5507cfcf7a4a58d42b6107861eddcd889da104f8a7eb6aedd44ebc84730e1b45f33105cbc849774c94d' +
  '6feedbb067f19e405e8b17385c0fd728ad6e0d9a17492525a5d8b44830cc0e8a095aa7aa0b5a8575e7426e07d28d58d7' +
  'f38fcfefe8682ee91b66e6d620382542909134e981a0f7a00b0753994616db7f1bd3497b72c8f29416662031b7dbc4a4' +
  'f5a087e8c3e74185c682ea788bdaf911ae5916f3b93dea43da1c3996b7a369945f2ee3fdf1af2a141173b2c74bb12c0e' +
  '2cb6de49e04b00dc3198233adb354b58de41130445b44513ff2a627dc5e75278865aada07ab36fcc65070f5bdca2f3bb' +
  '1b7f3f3414ab868a5d8459d73adecd531d12d85d8280d29eede645b4d1dbe4e2200b9f0de6bc7a23e09cb41ca0182a1b' +
  'a8adc8a7799d6f3d418d45ea2869e70e28293b1dc22bfcf1834077ad088b8f13b93e823c11ca2f61dddbb8f55fb25988' +
  'd0f0c5ef9c05aed218663be4ab2c81e1f20b66225628334e1c14d622ab1c2cf3648fdf681036faddea05403fccd6d9ca' +
  'fc86852afa0b0e6c25eba8475de9f1796146ce24555a7e927ed0c59d1109ebf302d53c11e1e1cc091f8f508e1e9671de' +
  '44b6b3384929c5955776342cd8528d74156a55e6744376a322ff772968bb14340e378e76618efa9f675523bc33aff48f' +
  'b7b23971178c84189d1d5dc8d0110ff850d51e06fcd94eae957bf716d9642f1e58d36637bf3d07e6bb4f316be39f79c7' +
  'd0a3606fc196f4967f9ee8706de76a7de95650e857790e6db66e165895bd33923007383c32d83b311517c20b3c3190d8' +
  'd2e17f1ade5abc0c8bad36456427181cac2564a6d057ccd57a213e395da301d3d92153895f404f61491db6b8b7d68b1a' +
  'e57825e9bf9ba60ebd9594a61214e8c7a465302dc28fb20bd099c669ef3e672d9e4c30980a5d04e3d9d370040b026bb9' +
  '28ebffd09b863ce9dd89269ca2c1b7dab0927122a9e1c05cf59baef152588cd79b7670d732273363651d7c9d53887393' +
  '2b38819aff4cea072aa200bcdf42477d57318547c3c71b98874bb254833deb112d9f28dc7dd3ce77f9da7193eb31978f' +
  '3bd2ce557338741afd9a7fd00546c5caeacad52cffaf6fdd0a66c2563a0979372636ec971179a4be4d927e2e91a7391b' +
  '5371b857e1e1fe37400b1fd621def09654c94c38578631d16bec498e476f28d3db6cced695a0c6d59dddac519415a20d' +
  '7710158be7e33f7ed81ae68c1edd893cf5b8cc646acc1e148f562668905749b72cfe7b0a6671c30b5f04fb8861a3413e' +
  '5552ad88355dabbde1ba6cb8255174c0032fbd0f64d6cbf96f1837fe051678af9855d145fbf75d313270afa268c7b6f1' +
  '993cc90f65aa45606fd8e942ea1dbf589797bd21a1380f3356b910c9f1eec85d1cfc791cfb0318a1bfe49edf34b4c5d1' +
  '86a4fa1a90833290ac72a8be50fb5b6724f79c135372375d9a9a22a24baadb1e1325a0bf9b61fd90f7701bb0b6bfebe3' +
  'e7eda4a4d473d94ae800beb238ba5d5a213be99bfdd50b7b2cad6c90e440fa043ec91215165c1f377b213ea2a14dc86d' +
  '15d12d1b0c56861ba115cd27e2c947dd0bfe1a0cee4f390d64be035e6f1e363e5812c115f6bbe9d428e67d7c1d032da0' +
  'd562290ddf3779a29f3cf286e5343b0d65ff49401f271e02373bc69e3bd6a0127a24d5e7210e48a9fb9c630bbcf3b487' +
  '3aa6a8148d8f1b95fa83f041bc9958b67dee1ec15834ceea61a192cd47360448956ea24925bdd9d90af038382abf45d3' +
  '3459738a0c38a51e266f9b8258888d7710325a9bbd43b90c6cc56587965aeb0058896d61645c13d34947d14f3d50f777' +
  '70ab8663752a71725e69d0c355e02debd124698f66324393cf0102f26183bcc9557c02f2910b424b4aa21716e363accb' +
  'f88cd2c26f75e5581fa5226c3eaece3512753b85bc92a837d74835f8c1afb33745d639043cdb57e3e8d51c1e265f2ba2' +
  'e0cc1fc62b53bca23788cf143de0d8582cd5bcf16016a59d0458d17db20435d48bc604bbcb59abf0f8634f444912de57' +
  'deb78cf476e416eddbff4c0b9ac28a14f18fca4ad08305b47840581d88a4d468f001c02682fa5086f6623cd32a138701' +
  'a5002f3fe1f24d8386a1292066ef6b78c57570a1e877456e1a996c23fdc6d260409f6af8b2111cce2372acd937278745' +
  '4bca0dc087fcfe40b0a16c7f604337162ee1ebadef9913c87006e35b42da1c4ac02994c66fb4966932d4b8154cad844c' +
  'a5afbfa2bd99f5a3019c1466f3a6a338e52487ccef7e0b28e8e81a5c26a8f6a4aefe39bc8e0525fe0868867a532b5f31' +
  '5c915b187ac7061e41f524d76da5a6d463427c5bd16bdb8c3213a5c5c06e0bcbd6b9057b7bf0477b6772820fc74b5fe7' +
  '514c3e0ff44c41b54ca8b17643335df6b47b3183bb843c777773f5227e814acdb52fc6f8182e8631e09f855a98a15280' +
  'e2c1743c94070633e6e0c96e8800c548bd5b240a6baa237408dbe882c550770945a1e08c1def1d053cc8a5ce328f325b' +
  '1016b5aaac255a8b2eadbeeffaf07d79204e5b6f2f10f88406dfa1cd4e5cc12436124e5ac8b382ff148a0517770221a3' +
  'ea302f714386d907771bbbdc0162978330c75f2b9b8a1f32e42c49de62659d177b7311bebb5dc9cd91c4782d97649f96' +
  '53a86123f428e2af71eac7fcc33c2344282df772583b695de9fb6576d2587519c0e1a219291eb0c1ecf4405236f20041' +
  '4ff214930f486d34ed8cfaf19dfe1d9306824921a4d39785f06f441d83809701a1cb5e24bfafeefec3ad1b0247e34859';
MODELS['TH-D74'].ref.fwBlocks = FW_BLOCKS_D74;
// D75 V1.03: SHA-256 of the stock segments as the updater carries them, and of the assembled image (hashes only)
// (computed by web/tests/importer_ref.mjs from TH-D75_V103_e.exe; the J updater carries the same segments)
MODELS['TH-D75'].assembled = '18ab160a927c17da88fb6744c0640d2b5dec02c8ab5433f546ca739da296db19';
MODELS['TH-D75'].ref = {
  seg: { [FW]: '193963ca4b7a38392815686893858eec20292b629fe999f10b93a22a3a8e4001',
    [IMG]: '5de5cfe541d59c1611cc25a95c04ead6b61328775c2cdf82667647b6f04bfcd7',
    [DSP]: '76bf0b6e68db12c8ffe63a94fc5171c201c596ac875f2df61443b55f6bd01549',
    [FONT]: '9c77c21333b8f69b4aa934734faaa56728bf0c6df4e226806e3cbeabd770e072',
    [VOICE]: '861082d1cfd24ac048b1c576d7421da06c8c6df55feaa48959d7fa7bc05928a9' },
  bannerWith: VOICE,               // the 32-byte banner is short text: hashed only together with VOICE DATA
  banner: 'a187e0549c00e41ab0e9608f5486e60e0eb8763292bc5ab00a2b995e5317870b',
  fwHeader: '93fc24233f2a1dea50edcf55ce196dd7b00f44164eb59f16cdfc0ad2df99bae2',
};

const fail = msg => { throw new Error(msg); };
const enc = s => Array.from(s, c => c.charCodeAt(0));
function find(b, s, from = 0) {
  const t = typeof s === 'string' ? enc(s) : s, n = b.length - t.length, t0 = t[0];
  for (let i = b.indexOf(t0, from); i >= 0 && i <= n; i = b.indexOf(t0, i + 1)) {
    let j = 1;
    while (j < t.length && b[i + j] === t[j]) j++;
    if (j === t.length) return i;
  }
  return -1;
}
const u16 = (b, o) => b[o] | b[o + 1] << 8, u32 = (b, o) => (b[o] | b[o + 1] << 8 | b[o + 2] << 16 | b[o + 3] << 24) >>> 0;
const be32 = (b, o) => (b[o] << 24 | b[o + 1] << 16 | b[o + 2] << 8 | b[o + 3]) >>> 0;
const hex = a => Array.from(new Uint8Array(a), x => x.toString(16).padStart(2, '0')).join('');
async function sha256(b) {
  const c = globalThis.crypto && globalThis.crypto.subtle;
  if (!c) fail('This browser cannot compute SHA-256 here (open the page from https:// or a file).');
  return hex(await c.digest('SHA-256', b));
}
function sum16(data, size) {         // 16-bit word sum, data padded with 0xFF to size
  let s = 0;
  for (let i = 0; i < size; i += 2) s += (i < data.length ? data[i] : 0xFF) | (i + 1 < data.length ? data[i + 1] : 0xFF) << 8;
  return s & 0xFFFF;
}

// ------------------------------------------------------------------------------------------------- zip (deflate)
function inflate(b, p = 0, end = b.length, size = 65536) {
  let bit = 0, n = 0, out = new Uint8Array(size), o = 0;
  const need = k => { while (n < k) { if (p >= end + 4) fail('The zip file is damaged (deflate: out of data).'); bit |= (p < end ? b[p] : 0) << n; p++; n += 8; } };
  const get = k => { if (!k) return 0; need(k); const v = bit & ((1 << k) - 1); bit >>>= k; n -= k; return v; };
  const grow = k => { if (o + k > out.length) { const q = new Uint8Array(Math.max(out.length * 2, o + k)); q.set(out); out = q; } };
  const tree = l => { const c = new Uint16Array(16), f = new Uint16Array(16), s = new Uint16Array(l.length); for (const x of l) c[x]++; c[0] = 0;
    for (let i = 1; i < 16; i++) f[i] = f[i - 1] + c[i - 1]; l.forEach((x, i) => { if (x) s[f[x]++] = i; }); return { c, s }; };
  const sym = t => { let code = 0, first = 0, idx = 0; for (let l = 1; l < 16; l++) { code |= get(1); const c = t.c[l];
    if (code - c < first) return t.s[idx + code - first]; idx += c; first = (first + c) << 1; code <<= 1; } fail('The zip file is damaged (deflate: bad code).'); };
  const LB = [3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258];
  const LE = [0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0];
  const DB = [1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577];
  const DE = [0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13];
  const fixedL = tree([...Array(288).keys()].map(i => i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8)), fixedD = tree(Array(30).fill(5));
  let last;
  do {
    last = get(1); const type = get(2);
    if (type === 0) { p -= n >> 3; bit = n = 0; const l = u16(b, p); if ((l ^ u16(b, p + 2)) !== 0xFFFF) fail('The zip file is damaged (stored block).');
      p += 4; if (p + l > end) fail('The zip file is damaged (out of data).'); grow(l); out.set(b.subarray(p, p + l), o); o += l; p += l; continue; }
    if (type === 3) fail('The zip file is damaged (block type).');
    let lt, dt;
    if (type === 1) { lt = fixedL; dt = fixedD; } else {
      const hl = get(5) + 257, hd = get(5) + 1, hc = get(4) + 4, cl = Array(19).fill(0);
      [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15].slice(0, hc).forEach(i => cl[i] = get(3));
      const ct = tree(cl), l = [];
      while (l.length < hl + hd) { const s = sym(ct); if (s < 16) l.push(s); else { const v = s === 16 ? l[l.length - 1] : 0;
        if (v === undefined) fail('The zip file is damaged (lengths).'); let r = s === 16 ? 3 + get(2) : s === 17 ? 3 + get(3) : 11 + get(7); while (r--) l.push(v); } }
      lt = tree(l.slice(0, hl)); dt = tree(l.slice(hl, hl + hd));
    }
    for (;;) {
      const s = sym(lt);
      if (s < 256) { grow(1); out[o++] = s; } else if (s === 256) break; else {
        if (s > 285) fail('The zip file is damaged (length).');
        const len = LB[s - 257] + get(LE[s - 257]), d = sym(dt); if (d > 29) fail('The zip file is damaged (distance).');
        const dist = DB[d] + get(DE[d]); if (dist > o) fail('The zip file is damaged (distance).');
        grow(len); for (let i = 0; i < len; i++) { out[o] = out[o - dist]; o++; }
      }
    }
  } while (!last);
  return out.subarray(0, o);
}
function* zipEntries(b) {
  let e = b.length - 22; while (e >= 0 && u32(b, e) !== 0x06054B50) e--; if (e < 0) return;
  let p = u32(b, e + 16);
  for (let i = u16(b, e + 10); i-- && u32(b, p) === 0x02014B50;) {
    const m = u16(b, p + 10), cs = u32(b, p + 20), us = u32(b, p + 24), nl = u16(b, p + 28), h = u32(b, p + 42);
    const name = String.fromCharCode(...b.subarray(p + 46, p + 46 + nl));
    p += 46 + nl + u16(b, p + 30) + u16(b, p + 32);
    if (us > 96e6 || !/\.exe$/i.test(name)) continue;
    const s = h + 30 + u16(b, h + 26) + u16(b, h + 28);
    yield [name, () => m === 0 ? b.subarray(s, s + cs) : m === 8 ? inflate(b, s, s + cs, us) : fail('The zip file uses a compression this page does not know.')];
  }
}

// -------------------------------------------------------------------------------------------------- decoder
const HEXV = new Int16Array(256).fill(-1);
for (let i = 0; i < 16; i++) { HEXV['0123456789abcdef'.charCodeAt(i)] = i; HEXV['0123456789ABCDEF'.charCodeAt(i)] = i; }
function resource(exe, model) {
  const m = enc(model.mark), i = find(exe, m);
  if (i < 0) return null;
  const off = i + m.length + 1;
  if (off + 4 > exe.length) fail('The firmware inside the updater is cut short.');
  const n = u32(exe, off);
  if (off + 4 + n > exe.length) fail('The firmware inside the updater is cut short.');
  return exe.subarray(off + 4, off + 4 + n);
}
// the updater's lines: a first character, then hex pairs under one running key (c = d = 39)
function decode(res, progress) {
  const glob = {}, segs = [];
  let cur = null, c = 39, line = new Uint8Array(4096), i = 0, nextTick = 0;
  const N = res.length;
  while (i < N) {
    while (i < N && res[i] <= 32) i++;
    if (i >= N) break;
    const first = res[i++];
    let j = i, k = 1;
    while (j < N && res[j] > 32) j++;
    if ((j - i) & 1) fail('The updater is damaged (a firmware line has an odd number of hex digits).');
    const len = (j - i) >> 1;
    if (len > line.length) line = new Uint8Array(len * 2);
    for (let q = i; q < j; q += 2, k++) {
      const hi = HEXV[res[q]], lo = HEXV[res[q + 1]];
      if (hi < 0 || lo < 0) fail('The updater is damaged (a firmware line is not hexadecimal).');
      line[k - 1] = (((hi << 4 | lo) ^ (k & 1 ? 0xFF : 0)) - c) & 0xFF;
      c = (c + 39) & 0xFF;
    }
    i = j;
    const p = line.subarray(0, len);
    if (first === 0x24) {             // '$': header text
      const s = String.fromCharCode(...p);
      if (s[0] === '#' && s.includes('=')) { const e = s.indexOf('='), key = s.slice(1, e); if (!(key in glob)) glob[key] = s.slice(e + 1); }
      else if (s === '$ST') { cur = { hdr: {}, recs: [] }; segs.push(cur); }
      else if (s[0] === '$' && s.includes('=') && cur) { const e = s.indexOf('='); cur.hdr[s.slice(1, e)] = s.slice(e + 1); }
    } else if (cur && len) cur.recs.push(p.slice());
    if (progress && i >= nextTick) { progress(i / N); nextTick = i + (N >> 6); }
  }
  if (!segs.length) fail('The updater carries no firmware segments.');
  return { glob, segs };
}
function flat(seg) {
  const span = Math.max(seg.DL, seg.CL, seg.EL), data = new Uint8Array(span).fill(0xFF);
  let block = 0, bad = 0;
  for (const p of seg.recs) {
    if (p.length < 5 || p.length !== p[0] + 5) fail(`The updater is damaged (a record of segment 0x${seg.sa.toString(16)} has the wrong length).`);
    const n = p[0], a = p[1] << 8 | p[2], typ = p[3];
    let s = 0; for (const x of p) s += x; if (s & 0xFF) bad++;
    if (typ === 4) block = p[4] << 8 | p[5];
    else if (typ === 0) { const o = block * 0x10000 + a; if (o + n > span) fail('The updater is damaged (a record lies outside its segment).'); data.set(p.subarray(4, 4 + n), o); }
    else if (typ !== 1) fail(`The updater is damaged (a record of unknown type ${typ}).`);
  }
  seg.data = data; seg.bad = bad;
}
function checkUpdater(model, u) {
  const got = u.segs.map(s => [s.sa, s.ET, s.DL, s.CL, s.EL].join());
  if (got.join(';') !== model.layout.map(l => l.join()).join(';'))
    fail(`This ${model.name} updater does not have the ${model.version} segment list (another version, or a damaged file).`);
  const g = u.by;
  for (const s of u.segs) {
    if (s.sa - FLASH_BASE < UPDATE_FIRST) fail('The updater writes below the firmware area: refused.');
    if (s.bad && s.sa !== CHK && s.sa !== BANNER) fail(`The updater is damaged (${s.bad} record checksum errors in ${NAMES[s.sa]}).`);
  }
  const fw = g[FW].data;
  for (let i = 0x40; i < 0x64; i++) if (i !== 0x60 && i !== 0x61 && fw[i] !== 0xFF) fail('The updater is damaged (FIRMWARE carries bytes where the final writes go).');
  for (const sa of model.layout.map(l => l[0]).filter(sa => sa !== FW && sa !== CHK && sa !== BANNER)) {
    const s = g[sa]; if (sum16(s.data, s.CL) !== s.CA || s.CA !== s.CB) fail(`The updater is damaged (${NAMES[sa]}: its check value is wrong).`);
  }
  const full = fw.slice(); full.set(g[BANNER].data.subarray(0, 0x20), 0x40);
  if (sum16(fw, 0x280000) !== g[FW].CA || sum16(full, 0x280000) !== g[FW].CB) fail('The updater is damaged (FIRMWARE: its check values are wrong).');
  const fc = parseInt(u.glob.FC, 16);
  if (!(fc >= 0)) fail('The updater is damaged (no final check value).');
  if (((g[FW].CB + g[IMG].CA + g[DSP].CA) & 0xFFFF) !== fc) fail('The updater is damaged (the final check value is wrong).');
  if (u16(g[CHK].data, 0) !== fc) fail('The updater is damaged (the check bytes are wrong).');
}
function assemble(u) {
  const flash = new Uint8Array(FLASH_SIZE).fill(0xFF);
  for (const s of u.segs) {
    const off = s.sa - FLASH_BASE;
    if (off + s.data.length > FLASH_SIZE) fail('A segment does not fit the flash.');
    if (s.sa === CHK || s.sa === BANNER) for (let i = 0; i < s.data.length; i++) if (flash[off + i] !== 0xFF) fail('The final writes would overwrite written flash.');
    flash.set(s.data, off);
  }
  return flash;
}
// {SA: bytes} of an assembled image cut as the updater lays it out (FIRMWARE with its final writes still erased)
function segmentsOf(model, flash) {
  const out = {};
  for (const [sa, , dl, cl, el] of model.layout) { const off = sa - FLASH_BASE; out[sa] = flash.slice(off, off + Math.max(dl, cl, el)); }
  out[FW].fill(0xFF, 0x40, 0x60); out[FW].fill(0xFF, 0x62, 0x64);
  return out;
}
const cat = (a, b) => { const r = new Uint8Array(a.length + b.length); r.set(a); r.set(b, a.length); return r; };
function masked(data, ranges) { const b = data.slice(); for (const [lo, hi] of ranges) b.fill(0xFF, lo, hi); return b; }

// ---------------------------------------------------------------------------------------- classification
async function classifyD74(model, n) {
  const ref = model.ref, probs = [], out = {};
  for (const sa of [DATA, FONT]) if (await sha256(n[sa]) !== ref.seg[sa]) probs.push(`${NAMES[sa]} differs from stock (FrankenVerter never changes it)`);
  if (await sha256(cat(n[BANNER], n[DATA])) !== ref.banner && await sha256(n[DATA]) === ref.seg[DATA]) probs.push(`${NAMES[BANNER]} differs from stock`);
  const fw = n[FW];
  if (await sha256(fw) !== ref.seg[FW]) {
    if (await sha256(fw.subarray(0, FW_HEADER)) !== ref.fwHeader) probs.push('FIRMWARE: its header differs from stock');
    const codeOff = model.fwCodeSpace[0] - 0xC0000000;
    let changed = 0;
    for (let k = 0; k < codeOff / BLOCK; k++) {
      const want = ref.fwBlocks.slice(k * BLOCK_HEX, (k + 1) * BLOCK_HEX);
      if (want[0] === '-') continue;
      if ((await sha256(fw.subarray(Math.max(FW_HEADER, k * BLOCK), (k + 1) * BLOCK))).slice(0, BLOCK_HEX) !== want) changed++;
    }
    if (changed > FW_SITES_MAX) probs.push(`FIRMWARE: ${changed} blocks of its code differ from stock`);
    out.fwBlocksChanged = changed;
  }
  const dsp = n[DSP];
  if (await sha256(dsp) !== ref.seg[DSP]) {
    const ranges = [];
    for (const [addr, k] of model.dspStubs.concat([[model.dspModule[0], model.dspModule[1] - model.dspModule[0]]]))
      for (const [poff, size, base] of model.dspPieces) if (base <= addr && addr < base + size) ranges.push([poff + addr - base, poff + addr - base + k]);
    if (await sha256(masked(dsp, ranges)) !== ref.dspMasked) probs.push("DSP program differs from stock outside FrankenVerter's stubs and module window");
    out.dspChanged = true;
  }
  const img = n[IMG];
  if (await sha256(img) !== ref.seg[IMG]) {
    const lo = u32(img, 0x30 + 4 * IMG_SPLASH), hi = u32(img, 0x34 + 4 * IMG_SPLASH);
    if (!(0x30 < lo && lo < hi && hi <= img.length) || await sha256(masked(img, [[lo, hi]])) !== ref.imgMasked) probs.push('IMAGE DATA differs from stock outside the power-on picture');
    else if (PNG_SIG.some((x, i) => img[lo + i] !== x)) probs.push('IMAGE DATA: the new power-on picture is not a PNG');
    else if (be32(img, lo + 16) !== ref.splashSize[0] || be32(img, lo + 20) !== ref.splashSize[1]) probs.push('IMAGE DATA: the new power-on picture does not have the stock size');
    out.imgChanged = true;
  }
  return { kind: probs.length ? 'modified' : 'frank', outsideWindows: probs, ...out };
}
async function classifyD75(model, n) {
  const ref = model.ref, probs = [];
  if (!ref) return { kind: 'modified', outsideWindows: ['no stock reference for this radio in this page'] };
  for (const sa of model.fixed) if (await sha256(n[sa]) !== ref.seg[sa]) probs.push(`${NAMES[sa]} differs from stock (FrankenVerter never changes it)`);
  if (await sha256(cat(n[BANNER], n[ref.bannerWith])) !== ref.banner && await sha256(n[ref.bannerWith]) === ref.seg[ref.bannerWith])
    probs.push(`${NAMES[BANNER]} differs from stock`);
  if (await sha256(n[FW].subarray(0, FW_HEADER)) !== ref.fwHeader) probs.push('FIRMWARE: its header differs from stock');
  return { kind: probs.length ? 'modified' : 'frank', outsideWindows: probs };
}

// --------------------------------------------------------------------------------------------------- import
async function importUpdater(input, opt = {}) {
  const progress = opt.progress || (() => {});
  let b = input;
  if (typeof Blob !== 'undefined' && input instanceof Blob) b = await input.arrayBuffer();
  b = b instanceof Uint8Array ? b : new Uint8Array(b.buffer ? b.buffer : b);
  progress('check', 0);
  if (b.length > 128e6) fail('That file is too big to be a TH-D74 or TH-D75 updater.');
  if (u32(b, 0) === 0x04034B50) {          // the .zip Kenwood's page offers: take the updater inside
    for (const [, get] of zipEntries(b)) {
      progress('unzip', 0);
      const exe = get();
      if (Object.values(MODELS).some(m => find(exe, m.mark) >= 0)) { b = exe; break; }
    }
  }
  let model = null, res = null;
  for (const [name, m] of Object.entries(MODELS)) { m.name = name; if ((res = resource(b, m))) { model = m; break; } }
  if (!model) fail('This is not a TH-D74 or TH-D75 firmware updater (no firmware inside). Pick the .exe (or the .zip) from Kenwood\'s page.');
  const u = decode(res, f => progress('decode', f));
  const ver = (u.glob.FV || '').replace(/["\s]/g, '');
  if (!ver.startsWith(model.version)) fail(`This is the ${model.name} updater ${ver || '(no version)'}; this emulator runs ${model.version} only.`);
  u.by = {};
  for (const s of u.segs) {
    const h = s.hdr, num = k => parseInt(h[k] || '0', 16);
    s.sa = parseInt(h.SA, 16); s.DL = num('DL'); s.CL = num('CL'); s.EL = num('EL'); s.CB = num('CB'); s.CA = num('CA'); s.ET = parseInt(h.ET ?? '-1', 10);
    if (!(s.sa >= 0) || [s.DL, s.CL, s.EL, s.ET].some(x => Number.isNaN(x))) fail('The updater is damaged (a segment header is malformed).');
    if (u.by[s.sa]) fail('The updater is damaged (two segments at one address).');
    u.by[s.sa] = s; flat(s); s.recs = null;
  }
  progress('build', 0);
  checkUpdater(model, u);
  const image = assemble(u);
  const segs = segmentsOf(model, image);
  let kind, detail = {};
  const ref = model.ref;
  const stock = ref && (await Promise.all(Object.keys(ref.seg).map(async sa => await sha256(segs[sa]) === ref.seg[sa]))).every(Boolean) &&
    (ref.bannerWith ? await sha256(cat(segs[BANNER], segs[ref.bannerWith])) : await sha256(segs[BANNER])) === ref.banner;
  if (stock) kind = 'stock';
  else { detail = model.name === 'TH-D74' ? await classifyD74(model, segs) : await classifyD75(model, segs); kind = detail.kind; }
  const hdr = String.fromCharCode(...image.subarray(0x200080, 0x200090));
  if (hdr !== model.header) fail(`The firmware header is not "${model.header}": refused.`);
  progress('ready', 1);
  return { model: model.name, version: model.version, kind, image, machine: model.name === 'TH-D75' ? 'thd75' : 'thd74', detail };
}

return { importUpdater, MODELS, _internal: { decode, assemble, segmentsOf, sha256, sum16, inflate, find } };
})();
if (typeof module !== 'undefined') module.exports = THD7X_IMPORT;
