/*__NORECALL_WIN_PATCH_V1__*/
var __nrLogPath = null, __nrCount = 0;
function __nrLog(e) {
  try {
    if (!__nrLogPath) {
      var f = require("fs"), p = require("path");
      __nrLogPath = p.join(process.env.APPDATA || "", "XFRHTX", "applog");
      f.mkdirSync(__nrLogPath, { recursive: true });
      __nrLogPath = p.join(__nrLogPath, "norecall.log");
    }
    require("fs").appendFileSync(__nrLogPath, "[" + new Date().toISOString() + "] " + e + "\n");
  } catch (_) {}
}
function __nrNeutralize(v, depth) {
  if (depth > 24 || !v || "object" !== typeof v) return v;
  if (Array.isArray(v)) {
    for (var i = 0; i < v.length; i++) v[i] = __nrNeutralize(v[i], depth + 1);
    return v;
  }
  if (true === v.isCanceled || 1 === v.isCanceled || "1" === v.isCanceled) {
    v.isCanceled = false;
    if (v.cancelTimestamp) v.cancelTimestamp = 0;
    try {
      var c = v.content;
      if ("string" === typeof c && c) {
        var o = JSON.parse(c);
        var mark = "（这是被撤回）";
        if (o && "object" === typeof o && JSON.stringify(o).indexOf(mark) < 0) {
          if (1 === v.type && "string" === typeof o.content) o.content += mark;
          else if (6 === v.type && "string" === typeof o.name) {
            var d = o.name.lastIndexOf(".");
            o.name = d > 0 ? o.name.slice(0, d) + mark + o.name.slice(d) : o.name + mark;
          }
          v.content = JSON.stringify(o);
        }
      }
    } catch (_) {}
    __nrCount++;
    __nrLog("NEUTRALIZED #" + __nrCount + " id=" + v.id + " type=" + v.type + " sender=" + v.sender);
  }
  for (var k in v) {
    if (Object.prototype.hasOwnProperty.call(v, k)) {
      var t = v[k];
      if (t && "object" === typeof t) __nrNeutralize(t, depth + 1);
    }
  }
  return v;
}
