const fs = require('fs');
const vm = require('vm');
const path = require('path');

const DIR = __dirname;
const patched = process.argv[2] || path.join(DIR, 'test_app.asar');
const orig = patched + '.norecall.bak';

function readAsar(file) {
  const fd = fs.openSync(file, 'r');
  const head = Buffer.alloc(16);
  fs.readSync(fd, head, 0, 16, 0);
  const [a, b, c, d] = [0, 4, 8, 12].map(i => head.readUInt32LE(i));
  const jbuf = Buffer.alloc(d);
  fs.readSync(fd, jbuf, 0, d, 16);
  const hdr = JSON.parse(jbuf.toString('utf8'));
  const base = 12 + c;
  const node = hdr.files['main.js'];
  const m = Buffer.alloc(node.size);
  fs.readSync(fd, m, 0, node.size, base + Number(node.offset));
  fs.closeSync(fd);
  return { hdr, base, main: m.toString('utf8') };
}

const A = readAsar(orig);
const B = readAsar(patched);

// 1) 除 main.js 外所有文件的字节内容必须完全一致
function allLeaves(hdr) {
  const out = [];
  (function walk(node, p) {
    if (!node.files) return;
    for (const k of Object.keys(node.files)) {
      const c = node.files[k], np = p + '/' + k;
      if (c.files) walk(c, np);
      else if (c.offset !== undefined) out.push([np, c]);
    }
  })(hdr, '');
  return out.sort((x, y) => x[0] < y[0] ? -1 : 1);
}
const la = allLeaves(A.hdr), lb = allLeaves(B.hdr);
console.log('file count:', la.length, lb.length);
if (la.length !== lb.length) process.exit(1);
let diffs = [];
for (let i = 0; i < la.length; i++) {
  if (la[i][0] !== lb[i][0]) { diffs.push('path:' + la[i][0]); continue; }
  if (la[i][0] === '/main.js') continue;
  const fa = fs.openSync(orig, 'r'), fb = fs.openSync(patched, 'r');
  const ba = Buffer.alloc(la[i][1].size), bb = Buffer.alloc(lb[i][1].size);
  fs.readSync(fa, ba, 0, ba.length, A.base + Number(la[i][1].offset));
  fs.readSync(fb, bb, 0, bb.length, B.base + Number(lb[i][1].offset));
  fs.closeSync(fa); fs.closeSync(fb);
  if (!ba.equals(bb)) diffs.push(la[i][0]);
}
console.log('content diff (excluding main.js):', diffs.length, diffs.slice(0, 5));
if (diffs.length) process.exit(1);

// 2) 语法检查
new vm.Script(B.main, { filename: 'main.js' });
console.log('main.js syntax: OK');

// 3) 提取注入代码 + le()，做功能回归
const start = B.main.indexOf('/*__NORECALL_WIN_PATCH_V1__*/');
const lePos = B.main.indexOf('\nfunction le(e)', start);
let i = B.main.indexOf('{', lePos), depth = 0, end = -1;
for (; i < B.main.length; i++) {
  if (B.main[i] === '{') depth++;
  else if (B.main[i] === '}') { depth--; if (depth === 0) { end = i + 1; break; } }
}
const snippet = B.main.slice(start, end);
const sandbox = {
  require, process, console, Date, JSON, Array, Object,
  __nrTest: null
};
vm.createContext(sandbox);
vm.runInContext(snippet + '\n__nrTest = le;', sandbox);
const le = sandbox.__nrTest;

function msg(id, type, content, isCanceled = true) {
  return {
    id, type, sender: 'uxfnx123', session: 'sess1', direction: 1,
    content: JSON.stringify(content), isCanceled, cancelTimestamp: 1798554855323,
    state: 0, time: 1798554855323
  };
}
const txt = { content: '@全体成员 没有填整体支出绩效目标请修改，立即修改！', contentZhTw: '', properties: {} };
const file = { name: '附件1：地方经费争取情况汇总12.15.xlsx', size: 12345, url: 'https://example/a.xlsx' };
const img = { id: '1640385438027587585_image@central', name: 'YbKJ9DSUThHagHMJNAgtMNJL.jpg_thumb.jpg', mime: 'image/jpg', status: 0 };

const cases = [
  ['文本实时撤回', JSON.stringify(msg('m1', 1, txt))],
  ['文件历史数组', JSON.stringify({ msgs: [msg('m2', 6, file), msg('m3', 1, txt, false)] })],
  ['图片实时撤回', JSON.stringify(msg('m4', 3, img))],
  ['嵌套同步结果', JSON.stringify({ result: { code: 0 }, content: { msgs: [msg('m5', 1, txt)] } })],
  ['非撤回消息不变', JSON.stringify({ a: 1, name: 'test' })],
];

for (const [name, raw] of cases) {
  const out = le(raw);
  console.log('---', name);
  console.log(JSON.stringify(out).slice(0, 420));
}
// 幂等性
const once = le(JSON.stringify(msg('m1', 1, txt)));
const twice = le(JSON.stringify(once));
console.log('idempotent:', JSON.stringify(once) === JSON.stringify(twice));
if (JSON.stringify(once) !== JSON.stringify(twice)) process.exit(1);
