/*
 * app.js — dive browser twin.
 *
 * A faithful, dependency-free WebGL port of the native WM's 3D model
 * (src/dive3d.c): same camera, same projection, same raycast picking,
 * same springs. Every window is a textured quad floating in desktop
 * space (X right, Y up, Z toward you) that you can grab and move in
 * all three planes, rotate, resize — wherever you want.
 */
"use strict";

/* ================= helpers ================= */
const clamp = (v, lo, hi) => v < lo ? lo : v > hi ? hi : v;
const lerp = (a, b, t) => a + (b - a) * t;
const wrapAngle = (a) => { while (a > Math.PI) a -= 2 * Math.PI; while (a < -Math.PI) a += 2 * Math.PI; return a; };
const DEG = Math.PI / 180;

/* vec3 as [x,y,z] */
const v3 = (x, y, z) => [x, y, z];
const vAdd = (a, b) => [a[0] + b[0], a[1] + b[1], a[2] + b[2]];
const vSub = (a, b) => [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
const vScale = (a, s) => [a[0] * s, a[1] * s, a[2] * s];
const vDot = (a, b) => a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
const vCross = (a, b) => [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]];
const vLen = (a) => Math.hypot(a[0], a[1], a[2]);
const vNorm = (a) => { const l = vLen(a) || 1; return [a[0] / l, a[1] / l, a[2] / l]; };
function rotX(v, a) { const c = Math.cos(a), s = Math.sin(a); return [v[0], c * v[1] - s * v[2], s * v[1] + c * v[2]]; }
function rotY(v, a) { const c = Math.cos(a), s = Math.sin(a); return [c * v[0] + s * v[2], v[1], -s * v[0] + c * v[2]]; }
function rotZ(v, a) { const c = Math.cos(a), s = Math.sin(a); return [c * v[0] - s * v[1], s * v[0] + c * v[1], v[2]]; }
/* window rotation R = Rz*Ry*Rx applied to a vector */
const applyRot = (v, w) => rotZ(rotY(rotX(v, w.pitch), w.yaw), w.roll);
const applyRotInv = (v, w) => rotX(rotY(rotZ(v, -w.roll), -w.yaw), -w.pitch);

/* ================= mat4 (column-major Float32Array) ================= */
function mIdent() { const m = new Float32Array(16); m[0] = m[5] = m[10] = m[15] = 1; return m; }
function mMul(a, b) {
  const r = new Float32Array(16);
  for (let c = 0; c < 4; c++) for (let row = 0; row < 4; row++) {
    let s = 0; for (let k = 0; k < 4; k++) s += a[k * 4 + row] * b[c * 4 + k];
    r[c * 4 + row] = s;
  }
  return r;
}
function mPerspective(fovy, aspect, near, far) {
  const m = new Float32Array(16); const f = 1 / Math.tan(fovy / 2);
  m[0] = f / aspect; m[5] = f;
  m[10] = (far + near) / (near - far); m[11] = -1;
  m[14] = (2 * far * near) / (near - far);
  return m;
}
function mLookAt(eye, center, up) {
  const fwd = vNorm(vSub(center, eye));
  const right = vNorm(vCross(fwd, up));
  const trueUp = vCross(right, fwd);
  const m = mIdent();
  m[0] = right[0]; m[4] = right[1]; m[8] = right[2];
  m[1] = trueUp[0]; m[5] = trueUp[1]; m[9] = trueUp[2];
  m[2] = -fwd[0]; m[6] = -fwd[1]; m[10] = -fwd[2];
  m[12] = -vDot(right, eye); m[13] = -vDot(trueUp, eye); m[14] = vDot(fwd, eye);
  return m;
}
const mTranslate = (t) => { const m = mIdent(); m[12] = t[0]; m[13] = t[1]; m[14] = t[2]; return m; };
const mScale = (x, y, z) => { const m = mIdent(); m[0] = x; m[5] = y; m[10] = z; return m; };
function mRotX(a) { const m = mIdent(), c = Math.cos(a), s = Math.sin(a); m[5] = c; m[6] = s; m[9] = -s; m[10] = c; return m; }
function mRotY(a) { const m = mIdent(), c = Math.cos(a), s = Math.sin(a); m[0] = c; m[2] = -s; m[8] = s; m[10] = c; return m; }
function mRotZ(a) { const m = mIdent(), c = Math.cos(a), s = Math.sin(a); m[0] = c; m[1] = s; m[4] = -s; m[5] = c; return m; }
function modelMatrix(w, padX, padY, zOff) {
  /* T(pos + normal*zOff) * Rz * Ry * Rx * S(w+pad, h+pad) */
  const n = applyRot([0, 0, 1], w);
  const pos = vAdd([w.x, w.y, w.z], vScale(n, zOff || 0));
  let m = mTranslate(pos);
  m = mMul(m, mRotZ(w.roll)); m = mMul(m, mRotY(w.yaw)); m = mMul(m, mRotX(w.pitch));
  m = mMul(m, mScale(w.w + (padX || 0), w.h + (padY || 0), 1));
  return m;
}

/* ================= camera (mirrors dive3d.c) ================= */
const cam = { pivot: [0, 0, 0], yaw: -0.14, pitch: 0.10, dist: 1700, fov: 55 };
const CAM_HOME = { yaw: -0.14, pitch: 0.10, dist: 1700 };
let camTween = null;
function camEye(c) {
  const cp = Math.cos(c.pitch);
  const dir = [Math.sin(c.yaw) * cp, Math.sin(c.pitch), Math.cos(c.yaw) * cp];
  return vAdd(c.pivot, vScale(dir, c.dist));
}
function camBasis(c) {
  const eye = camEye(c);
  const fwd = vNorm(vSub(c.pivot, eye));
  let right = vCross(fwd, [0, 1, 0]);
  if (vLen(right) < 1e-6) right = [1, 0, 0];
  right = vNorm(right);
  return { right, up: vCross(right, fwd), fwd, eye };
}
function rayFromScreen(sx, sy) {
  const b = camBasis(cam);
  const aspect = viewW / viewH;
  const t = Math.tan(cam.fov * DEG / 2);
  const nx = (sx / viewW) * 2 - 1, ny = 1 - (sy / viewH) * 2;
  const d = vAdd(b.fwd, vAdd(vScale(b.right, nx * t * aspect), vScale(b.up, ny * t)));
  return { ro: b.eye, rd: vNorm(d) };
}
function projectPoint(p) {
  const b = camBasis(cam);
  const rel = vSub(p, b.eye);
  const vx = vDot(rel, b.right), vy = vDot(rel, b.up), vz = -vDot(rel, b.fwd);
  if (vz > -1) return null;
  const f = 1 / Math.tan(cam.fov * DEG / 2);
  const aspect = viewW / viewH;
  return {
    x: ((f / aspect) * vx / -vz * 0.5 + 0.5) * viewW,
    y: (0.5 - f * vy / -vz * 0.5) * viewH,
    depth: -vz,
  };
}
/* ray vs rotated window plane — the core picking routine */
function raycastWin(w, ro, rd) {
  let lo = vSub(ro, [w.x, w.y, w.z]);
  let ld = rd;
  lo = applyRotInv(lo, w); ld = applyRotInv(ld, w);
  if (Math.abs(ld[2]) < 1e-9) return null;
  const t = -lo[2] / ld[2];
  if (t <= 0) return null;
  const hx = lo[0] + ld[0] * t, hy = lo[1] + ld[1] * t;
  if (Math.abs(hx) > w.w / 2 + 2 || Math.abs(hy) > w.h / 2 + 2) return null;
  return { t, lx: hx, ly: hy };
}
function rayPlaneZ(ro, rd, zc) {
  if (Math.abs(rd[2]) < 1e-9) return null;
  const t = (zc - ro[2]) / rd[2];
  return t < 0 ? null : vAdd(ro, vScale(rd, t));
}
function winDepth(w) {
  const b = camBasis(cam);
  return vDot(vSub([w.x, w.y, w.z], b.eye), b.fwd);
}

/* ================= WebGL setup ================= */
const canvas = document.getElementById("gl");
const gl = canvas.getContext("webgl", { alpha: false, antialias: true });
if (!gl) {
  document.getElementById("glError").hidden = false;
  throw new Error("WebGL unavailable");
}
let viewW = 1, viewH = 1;

const VS = `
attribute vec3 aPos; attribute vec2 aUv; attribute vec3 aNormal;
uniform mat4 uMVP; uniform mat3 uNormalMat;
varying vec2 vUv; varying vec3 vNormal;
void main(){ vUv=aUv; vNormal=uNormalMat*aNormal; gl_Position=uMVP*vec4(aPos,1.0); }`;
const FS = `
precision mediump float;
varying vec2 vUv; varying vec3 vNormal;
uniform sampler2D uTex; uniform float uUseTex; uniform vec4 uColor;
uniform float uFog; uniform vec3 uFogColor; uniform float uUnlit;
void main(){
  vec4 c = uUseTex > 0.5 ? texture2D(uTex, vUv) * uColor : uColor;
  if (uUnlit < 0.5) {
    float diff = 0.60 + 0.42 * max(dot(normalize(vNormal), normalize(vec3(-0.35,0.65,0.75))), 0.0);
    c.rgb *= diff;
  }
  c.rgb = mix(c.rgb, uFogColor, uFog);
  gl_FragColor = c;
}`;
function shader(type, src) {
  const s = gl.createShader(type);
  gl.shaderSource(s, src); gl.compileShader(s);
  if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) console.error(gl.getShaderInfoLog(s));
  return s;
}
const prog = gl.createProgram();
gl.attachShader(prog, shader(gl.VERTEX_SHADER, VS));
gl.attachShader(prog, shader(gl.FRAGMENT_SHADER, FS));
gl.linkProgram(prog); gl.useProgram(prog);
const U = {}, A = {};
for (const n of ["uMVP", "uNormalMat", "uTex", "uUseTex", "uColor", "uFog", "uFogColor", "uUnlit"]) U[n] = gl.getUniformLocation(prog, n);
for (const n of ["aPos", "aUv", "aNormal"]) A[n] = gl.getAttribLocation(prog, n);

/* unit quad: corners TL TR BR BL, uv matching (flipY textures) */
const quadBuf = gl.createBuffer();
gl.bindBuffer(gl.ARRAY_BUFFER, quadBuf);
gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([
  // pos                     uv          normal
  -0.5, 0.5, 0,   0, 1,   0, 0, 1,
   0.5, 0.5, 0,   1, 1,   0, 0, 1,
   0.5,-0.5, 0,   1, 0,   0, 0, 1,
  -0.5,-0.5, 0,   0, 0,   0, 0, 1,
]), gl.STATIC_DRAW);
const lineBuf = gl.createBuffer();

function makeTex(drawFn, w, h) {
  const c = document.createElement("canvas"); c.width = w; c.height = h;
  drawFn(c.getContext("2d"), w, h);
  const tex = gl.createTexture();
  gl.bindTexture(gl.TEXTURE_2D, tex);
  gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, true);
  gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, c);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
  return tex;
}
const gridTex = makeTex((g, w, h) => {
  g.fillStyle = "#0c1424"; g.fillRect(0, 0, w, h);
  for (let i = 0; i <= w; i += 32) {
    g.strokeStyle = i % 128 === 0 ? "rgba(110,210,255,0.20)" : "rgba(110,210,255,0.07)";
    g.beginPath(); g.moveTo(i, 0); g.lineTo(i, h); g.stroke();
    g.beginPath(); g.moveTo(0, i); g.lineTo(w, i); g.stroke();
  }
}, 512, 512);
const shadowTex = makeTex((g, w, h) => {
  const rg = g.createRadialGradient(w/2, h/2, 10, w/2, h/2, w/2);
  rg.addColorStop(0, "rgba(0,0,0,0.55)"); rg.addColorStop(0.7, "rgba(0,0,0,0.28)"); rg.addColorStop(1, "rgba(0,0,0,0)");
  g.fillStyle = rg; g.fillRect(0, 0, w, h);
}, 256, 256);

let VP = mIdent();
function bindQuadAttribs(mode /* TRIANGLE_FAN or LINES */) {
  gl.bindBuffer(gl.ARRAY_BUFFER, mode === gl.LINES ? lineBuf : quadBuf);
  if (mode !== gl.LINES) {
    gl.enableVertexAttribArray(A.aPos); gl.enableVertexAttribArray(A.aUv); gl.enableVertexAttribArray(A.aNormal);
    gl.vertexAttribPointer(A.aPos, 3, gl.FLOAT, false, 32, 0);
    gl.vertexAttribPointer(A.aUv, 2, gl.FLOAT, false, 32, 12);
    gl.vertexAttribPointer(A.aNormal, 3, gl.FLOAT, false, 32, 20);
  } else {
    gl.enableVertexAttribArray(A.aPos);
    gl.disableVertexAttribArray(A.aUv); gl.disableVertexAttribArray(A.aNormal);
    gl.vertexAttrib2f(A.aUv, 0, 0); gl.vertexAttrib3f(A.aNormal, 0, 0, 1);
    gl.vertexAttribPointer(A.aPos, 3, gl.FLOAT, false, 0, 0);
  }
}
function drawQuad(model, opts) {
  const o = Object.assign({ tex: null, color: [1, 1, 1, 1], fog: 0, unlit: 0 }, opts || {});
  bindQuadAttribs(gl.TRIANGLE_FAN);
  gl.uniformMatrix4fv(U.uMVP, false, mMul(VP, model));
  // normal matrix = upper 3x3 of model
  const nm = new Float32Array([model[0], model[1], model[2], model[4], model[5], model[6], model[8], model[9], model[10]]);
  gl.uniformMatrix3fv(U.uNormalMat, false, nm);
  gl.uniform1f(U.uUseTex, o.tex ? 1 : 0);
  if (o.tex) { gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, o.tex); gl.uniform1i(U.uTex, 0); }
  else { gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, gridTex); gl.uniform1i(U.uTex, 0); }
  gl.uniform4fv(U.uColor, o.color);
  gl.uniform1f(U.uFog, o.fog);
  gl.uniform3fv(U.uFogColor, [0.027, 0.051, 0.094]);
  gl.uniform1f(U.uUnlit, o.unlit);
  gl.drawArrays(gl.TRIANGLE_FAN, 0, 4);
}
function drawLines(verts, color) {
  if (!verts.length) return;
  gl.bindBuffer(gl.ARRAY_BUFFER, lineBuf);
  gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(verts), gl.STREAM_DRAW);
  bindQuadAttribs(gl.LINES);
  gl.uniformMatrix4fv(U.uMVP, false, VP);
  gl.uniformMatrix3fv(U.uNormalMat, false, new Float32Array([1,0,0, 0,1,0, 0,0,1]));
  gl.uniform1f(U.uUseTex, 0); gl.uniform4fv(U.uColor, color);
  gl.uniform1f(U.uFog, 0); gl.uniform1f(U.uUnlit, 1);
  gl.drawArrays(gl.LINES, 0, verts.length / 3);
}

/* ================= window content painters ================= */
const TITLE_H = 42;
function rr(g, x, y, w, h, r) {
  g.beginPath();
  g.moveTo(x + r, y); g.arcTo(x + w, y, x + w, y + h, r); g.arcTo(x + w, y + h, x, y + h, r);
  g.arcTo(x, y + h, x, y, r); g.arcTo(x, y, x + w, y, r); g.closePath();
}
function drawTitlebar(win, g, W, H) {
  const focused = focusedId === win.id;
  const grad = g.createLinearGradient(0, 0, 0, TITLE_H);
  if (focused) { grad.addColorStop(0, "#1d3a58"); grad.addColorStop(1, "#152b44"); }
  else { grad.addColorStop(0, "#232932"); grad.addColorStop(1, "#1a2029"); }
  g.fillStyle = grad; g.fillRect(0, 0, W, TITLE_H);
  if (focused) { g.fillStyle = "#56e6ff"; g.fillRect(0, TITLE_H - 2, W, 2); }
  // traffic-light buttons: close / minimize / face-camera
  const btns = [["#ff5f57", "×"], ["#febc2e", "–"], ["#28c840", "⟲"]];
  btns.forEach(([col, glyph], i) => {
    const x = 26 + i * 26;
    g.fillStyle = col; g.beginPath(); g.arc(x, TITLE_H / 2, 9, 0, 7); g.fill();
    g.fillStyle = "rgba(0,0,0,0.55)"; g.font = "bold 11px sans-serif";
    g.textAlign = "center"; g.textBaseline = "middle";
    if (focused || i === 0) g.fillText(glyph, x, TITLE_H / 2 + 0.5);
  });
  g.textAlign = "left"; g.textBaseline = "middle";
  g.fillStyle = focused ? "#eaf6ff" : "#9db3c8";
  g.font = "600 15px system-ui, sans-serif";
  g.fillText(win.title, 112, TITLE_H / 2 + 1);
  // depth readout pill — the whole point of dive
  const ztxt = "Z " + (win.tz >= 0 ? "+" : "−") + Math.abs(Math.round(win.tz));
  g.font = "700 13px ui-monospace, monospace";
  const tw = g.measureText(ztxt).width + 20;
  g.fillStyle = focused ? "rgba(86,230,255,0.18)" : "rgba(255,255,255,0.06)";
  rr(g, W - tw - 12, 9, tw, 24, 12); g.fill();
  g.fillStyle = focused ? "#8beeff" : "#7d94ab";
  g.fillText(ztxt, W - tw, TITLE_H / 2 + 1);
}
function drawGrip(g, W, H, hover) {
  g.strokeStyle = hover ? "rgba(86,230,255,0.95)" : "rgba(255,255,255,0.35)";
  g.lineWidth = 2; g.beginPath();
  for (let i = 0; i < 3; i++) {
    const o = i * 9;
    g.moveTo(W - 10 - o, H - 4); g.lineTo(W - 4, H - 10 - o);
  }
  g.stroke();
}

const PAINTERS = {
  terminal(win, g, W, H, now) {
    g.fillStyle = "#0a1120"; g.fillRect(0, 0, W, H);
    g.font = "14px ui-monospace, Menlo, Consolas, monospace";
    g.textBaseline = "top"; g.textAlign = "left";
    const lineH = 21, top = TITLE_H + 14;
    const lines = win.termLines.slice(-Math.floor((H - top - 30) / lineH));
    lines.forEach((ln, i) => {
      g.fillStyle = ln.startsWith("visitor@") || ln.startsWith("$") ? "#7ee2a0"
        : ln.includes("dive:") ? "#ff8a94" : ln.trim() === "" ? "#597" : "#a9c8e8";
      g.fillText(ln, 16, top + i * lineH);
    });
    const y = top + lines.length * lineH;
    const prompt = `visitor@dive:~$ ${win.termInput}`;
    g.fillStyle = "#7ee2a0"; g.fillText("visitor@dive:~$", 16, y);
    g.fillStyle = "#eaf6ff";
    const pw = g.measureText("visitor@dive:~$ ").width;
    g.fillText(win.termInput, 16 + pw, y);
    if (Math.floor(now / 530) % 2 === 0) {
      const cw = g.measureText(win.termInput).width;
      g.fillStyle = "#56e6ff"; g.fillRect(16 + pw + cw + 2, y + 2, 9, 16);
    }
    g.fillStyle = "rgba(126,226,160,0.5)";
    g.font = "11px ui-monospace, monospace";
    g.fillText("type: help · spawn · clear · dive · exit   (scroll = push me in Z!)", 16, H - 22);
  },
  editor(win, g, W, H) {
    g.fillStyle = "#0d1524"; g.fillRect(0, 0, W, H);
    g.fillStyle = "#0a101d"; g.fillRect(0, TITLE_H, 52, H - TITLE_H);
    const code = [
      "// dive3d.c — every window is a quad in 3D space",
      "win3d_init(&w, 1, v3(-420, 140, 260), 680, 440);",
      "",
      "// THE killer feature: scroll while dragging",
      "w.target.z += -delta_y * 1.4;   // push / pull in Z",
      "",
      "// right-drag rotates the card",
      "w.t_yaw   += dx * 0.005;",
      "w.t_pitch += dy * 0.005;",
      "",
      "// picking = raycast against rotated planes",
      "if (win3d_raycast(&w, ro, rd, &t, &lx, &ly))",
      "    grab(w, lx, ly);            // even tilted, even buried",
    ];
    g.font = "14px ui-monospace, Menlo, Consolas, monospace";
    g.textBaseline = "top"; g.textAlign = "right";
    code.forEach((ln, i) => {
      const y = TITLE_H + 16 + i * 24;
      g.fillStyle = "#3d5a78"; g.fillText(String(i + 1), 40, y);
      g.textAlign = "left";
      g.fillStyle = ln.startsWith("//") ? "#5d7f9e" : ln.includes("target.z") ? "#8beeff" : "#c7dcf5";
      if (ln.includes("target.z")) { g.fillStyle = "rgba(86,230,255,0.10)"; g.fillRect(56, y - 2, W - 66, 20); g.fillStyle = "#8beeff"; }
      g.fillText(ln, 64, y);
      g.textAlign = "right";
    });
  },
  browser(win, g, W, H) {
    g.fillStyle = "#171d29"; g.fillRect(0, TITLE_H, W, H - TITLE_H);
    g.fillStyle = "#222b3a"; rr(g, 14, TITLE_H + 10, W - 28, 30, 8); g.fill();
    g.fillStyle = "#9fd0ff"; g.font = "13px ui-monospace, monospace";
    g.textAlign = "left"; g.textBaseline = "middle";
    g.fillText("🔒 dive.desktop/three-planes", 28, TITLE_H + 26);
    g.fillStyle = "#e8f3ff"; g.font = "700 25px system-ui, sans-serif";
    g.fillText("Your desktop has a third plane now.", 26, TITLE_H + 78);
    g.fillStyle = "#93a9c4"; g.font = "14px system-ui, sans-serif";
    g.fillText("Drag this window. Scroll. Watch it travel toward you through space.", 26, TITLE_H + 108);
    // hero picture
    const hy = TITLE_H + 132, hh = H - hy - 48;
    const grad = g.createLinearGradient(0, hy, 0, hy + hh);
    grad.addColorStop(0, "#3a6ea8"); grad.addColorStop(0.6, "#e88f4d"); grad.addColorStop(1, "#f6c177");
    g.fillStyle = grad; rr(g, 26, hy, W - 52, hh, 12); g.fill();
    g.fillStyle = "#ffe9b0"; g.beginPath(); g.arc(W - 150, hy + hh * 0.38, 26, 0, 7); g.fill();
    g.fillStyle = "#274b6e"; g.beginPath();
    g.moveTo(26, hy + hh); g.lineTo(26 + (W - 52) * 0.35, hy + hh * 0.45);
    g.lineTo(26 + (W - 52) * 0.6, hy + hh); g.closePath(); g.fill();
    g.fillStyle = "#1b3550"; g.beginPath();
    g.moveTo(26 + (W - 52) * 0.45, hy + hh); g.lineTo(26 + (W - 52) * 0.75, hy + hh * 0.55);
    g.lineTo(W - 26, hy + hh); g.closePath(); g.fill();
    g.fillStyle = "rgba(234,246,255,0.85)"; g.font = "600 13px system-ui, sans-serif";
    g.fillText("caption: this picture is flat. your windows no longer are.", 26, hy + hh + 22);
  },
  photos(win, g, W, H) {
    const grad = g.createLinearGradient(0, TITLE_H, 0, H - 74);
    grad.addColorStop(0, "#2c5f8a"); grad.addColorStop(0.55, "#e88f4d"); grad.addColorStop(0.72, "#f6c177"); grad.addColorStop(0.73, "#173a5c"); grad.addColorStop(1, "#0d2742");
    g.fillStyle = grad; g.fillRect(0, TITLE_H, W, H - TITLE_H - 74);
    g.fillStyle = "#ffedb5"; g.beginPath(); g.arc(W * 0.68, H * 0.42, 34, 0, 7); g.fill();
    g.fillStyle = "#31597f"; g.beginPath();
    g.moveTo(0, H - 74); g.lineTo(W * 0.3, H * 0.4); g.lineTo(W * 0.55, H - 74); g.closePath(); g.fill();
    g.fillStyle = "#223f5e"; g.beginPath();
    g.moveTo(W * 0.42, H - 74); g.lineTo(W * 0.72, H * 0.52); g.lineTo(W, H - 74); g.closePath(); g.fill();
    g.strokeStyle = "rgba(255,237,181,0.5)"; g.lineWidth = 3;
    g.beginPath(); g.moveTo(W * 0.62, H - 60); g.lineTo(W * 0.75, H - 60); g.stroke();
    g.beginPath(); g.moveTo(W * 0.58, H - 40); g.lineTo(W * 0.8, H - 40); g.stroke();
    // thumbnail strip labelling the three depth stops
    const stops = [["near  Z+800", "#f2a65a"], ["home  Z 0", "#7fb2e5"], ["far   Z−800", "#3a6ea8"]];
    stops.forEach(([label, col], i) => {
      const x = 14 + i * ((W - 40) / 3), tw = (W - 40) / 3 - 10;
      g.fillStyle = col; rr(g, x, H - 62, tw, 44, 8); g.fill();
      g.fillStyle = "rgba(255,255,255,0.92)"; g.font = "600 12px system-ui, sans-serif";
      g.textAlign = "center"; g.fillText(label, x + tw / 2, H - 40);
    });
    g.textAlign = "left";
  },
  music(win, g, W, H, now) {
    g.fillStyle = "#141021"; g.fillRect(0, TITLE_H, W, H - TITLE_H);
    const cx = W * 0.27, cy = TITLE_H + (H - TITLE_H) / 2 - 8;
    const grad = g.createRadialGradient(cx - 20, cy - 20, 10, cx, cy, 105);
    grad.addColorStop(0, "#ff8fb2"); grad.addColorStop(0.6, "#7c6cff"); grad.addColorStop(1, "#2a1d5e");
    g.fillStyle = grad; g.beginPath(); g.arc(cx, cy, 92, 0, 7); g.fill();
    g.fillStyle = "#141021"; g.beginPath(); g.arc(cx, cy, 30, 0, 7); g.fill();
    g.fillStyle = "#ff8fb2"; g.beginPath(); g.arc(cx, cy, 9, 0, 7); g.fill();
    g.textAlign = "left"; g.textBaseline = "alphabetic";
    g.fillStyle = "#f2eaff"; g.font = "700 24px system-ui, sans-serif";
    g.fillText("Midnight in Three Planes", W * 0.48, TITLE_H + 92);
    g.fillStyle = "#a78bdb"; g.font = "15px system-ui, sans-serif";
    g.fillText("The Compositors — from the album “Depth Charge”", W * 0.48, TITLE_H + 120);
    // equalizer
    const bars = 26, bx = W * 0.48, bw = (W - bx - 30) / bars;
    for (let i = 0; i < bars; i++) {
      const hgt = 14 + 58 * Math.abs(Math.sin(now / 420 + i * 0.7) * Math.sin(now / 900 + i * 0.23));
      g.fillStyle = i % 3 ? "#7c6cff" : "#ff8fb2";
      rr(g, bx + i * bw, TITLE_H + 250 - hgt, bw * 0.62, hgt, 3); g.fill();
    }
    g.fillStyle = "rgba(255,255,255,0.14)"; rr(g, bx, TITLE_H + 268, W - bx - 30, 6, 3); g.fill();
    g.fillStyle = "#56e6ff"; rr(g, bx, TITLE_H + 268, (W - bx - 30) * 0.38, 6, 3); g.fill();
    g.fillStyle = "#8f83b8"; g.font = "12px ui-monospace, monospace";
    g.fillText("1:12", bx, TITLE_H + 292); g.textAlign = "right"; g.fillText("−2:07  ·  scroll to push the vinyl away →", W - 30, TITLE_H + 292);
    g.textAlign = "left";
  },
};

const WIN_TYPES = {
  terminal: { icon: "⌨", title: "Terminal", w: 680, h: 440 },
  editor:   { icon: "📝", title: "dive3d.c — editor", w: 720, h: 470 },
  browser:  { icon: "🌐", title: "Browser", w: 760, h: 500 },
  photos:   { icon: "🏔", title: "Photos — coast.png", w: 640, h: 460 },
  music:    { icon: "🎵", title: "Music", w: 700, h: 440 },
};

/* ================= windows ================= */
let nextId = 1;
const windows = [];
let focusedId = null;
let terminalTypingWin = null; // set only by clicking a terminal's body

function spawnWindow(type, opts) {
  opts = opts || {};
  const spec = WIN_TYPES[type] || WIN_TYPES.terminal;
  const cw = spec.w, ch = spec.h;
  const c = document.createElement("canvas"); c.width = cw; c.height = ch;
  const tex = gl.createTexture();
  gl.bindTexture(gl.TEXTURE_2D, tex);
  gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, true);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
  gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, c);

  const n = windows.length;
  const win = {
    id: nextId++, type, title: spec.title,
    canvas: c, ctx: c.getContext("2d"), tex, cw, ch,
    w: spec.w, h: spec.h,
    x: 0, y: 0, z: -900, tx: 0, ty: 0, tz: 0,
    yaw: 0, pitch: 0, roll: 0, tyaw: 0, tpitch: 0, troll: 0,
    vx: 0, vy: 0, vz: 0,
    opacity: 0, tOpacity: 1,
    dragging: false, minimized: false, saved: null,
    dirty: true, lastZtxt: "", gripHover: false,
    termLines: [], termInput: "",
  };
  if (type === "terminal") {
    win.termLines = [
      "DIVE terminal — welcome, seaworthy one.",
      "You are inside a real 3D window manager.",
      "Every window floats in X, Y and Z. Try:",
      "  drag me · scroll = depth · right-drag = rotate",
      "Type 'help' below.",
      "",
    ];
  }
  Object.assign(win, {
    tx: opts.x !== undefined ? opts.x : (n % 3 - 1) * 240 + (Math.random() * 80 - 40),
    ty: opts.y !== undefined ? opts.y : (n % 2 ? -140 : 120),
    tz: opts.z !== undefined ? opts.z : -420 + (n % 5) * 230,
    tyaw: opts.yaw || 0, tpitch: opts.pitch || 0, troll: opts.roll || 0,
  });
  win.x = win.tx; win.y = win.ty; win.z = win.tz - 700; // spring-in from the deep
  windows.push(win);
  focusWin(win);
  rebuildDock();
  return win;
}

function redrawWin(win, now) {
  const g = win.ctx, W = win.cw, H = win.ch;
  g.save();
  rr(g, 0.5, 0.5, W - 1, H - 1, 10); g.clip();
  PAINTERS[win.type](win, g, W, H, now || performance.now());
  drawTitlebar(win, g, W, H);
  drawGrip(g, W, H, win.gripHover);
  g.restore();
  g.strokeStyle = focusedId === win.id ? "#56e6ff" : "rgba(160,190,220,0.28)";
  g.lineWidth = focusedId === win.id ? 2 : 1;
  rr(g, 1, 1, W - 2, H - 2, 10); g.stroke();
  gl.bindTexture(gl.TEXTURE_2D, win.tex);
  gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, true);
  gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, win.canvas);
  win.dirty = false;
  win.lastZtxt = String(Math.round(win.tz));
}

function closeWin(win) {
  const i = windows.indexOf(win);
  if (i < 0) return;
  windows.splice(i, 1);
  gl.deleteTexture(win.tex);
  if (focusedId === win.id) {
    focusedId = windows.length ? windows[windows.length - 1].id : null;
    const f = getWin(focusedId); if (f) f.dirty = true;
  }
  if (drag && drag.win === win) drag = null;
  rebuildDock(); syncPanel(true);
  toast(`Closed ${win.title} — it has sunk beneath the waves 🌊`);
}
const getWin = (id) => windows.find((w) => w.id === id) || null;
function focusWin(win) {
  terminalTypingWin = null; // re-set explicitly by a terminal body-click
  if (focusedId !== null && focusedId !== win.id) {
    const prev = getWin(focusedId); if (prev) prev.dirty = true;
  }
  focusedId = win.id;
  win.dirty = true;
  rebuildDock(); syncPanel(true);
}
function toggleMinimize(win) {
  if (!win.minimized) {
    win.saved = { tx: win.tx, ty: win.ty, tz: win.tz, tyaw: win.tyaw, tpitch: win.tpitch, troll: win.troll };
    win.minimized = true; win.tOpacity = 0;
    win.tx = win.tx * 0.4; win.ty = -1080; win.tz = 500;
  } else {
    win.minimized = false; win.tOpacity = 1;
    if (win.saved) Object.assign(win, win.saved);
  }
  win.dirty = true; rebuildDock(); syncPanel(true);
}

/* bounds — same volume as the C core, plus "never cross the camera" */
function clampWin(w) {
  w.tx = clamp(w.tx, -1700, 1700);
  w.ty = clamp(w.ty, -950, 950);
  w.tz = clamp(w.tz, -950, Math.min(1150, cam.dist - 460));
  w.tyaw = clamp(w.tyaw, -1.35, 1.35);
  w.tpitch = clamp(w.tpitch, -1.35, 1.35);
  w.troll = wrapAngle(w.troll);
}
function updateWin(w, dt) {
  const rate = w.dragging ? 22 : 7.5; // stiff while held, glidy after
  const k = 1 - Math.exp(-rate * dt);
  if (!w.dragging && !w.minimized) {
    w.tx += w.vx * dt; w.ty += w.vy * dt; w.tz += w.vz * dt;
    const decay = Math.exp(-3.2 * dt);
    w.vx *= decay; w.vy *= decay; w.vz *= decay;
    if (Math.hypot(w.vx, w.vy, w.vz) < 1) { w.vx = w.vy = w.vz = 0; }
    clampWin(w);
  }
  const px = w.x, py = w.y, pz = w.z;
  w.x = lerp(w.x, w.tx, k); w.y = lerp(w.y, w.ty, k); w.z = lerp(w.z, w.tz, k);
  if (w.dragging && dt > 0) {
    const vk = 0.5;
    w.vx = lerp(w.vx, (w.x - px) / dt, vk);
    w.vy = lerp(w.vy, (w.y - py) / dt, vk);
    w.vz = lerp(w.vz, (w.z - pz) / dt, vk);
  }
  w.yaw += wrapAngle(w.tyaw - w.yaw) * k;
  w.pitch += wrapAngle(w.tpitch - w.pitch) * k;
  w.roll += wrapAngle(w.troll - w.roll) * k;
  w.opacity = lerp(w.opacity, w.tOpacity, k);
  if (String(Math.round(w.tz)) !== w.lastZtxt) w.dirty = true;
}

/* ================= picking ================= */
function pick(sx, sy) {
  const { ro, rd } = rayFromScreen(sx, sy);
  let best = null;
  for (const w of windows) {
    if (w.minimized || w.opacity < 0.05) continue;
    const hit = raycastWin(w, ro, rd);
    if (hit && (!best || hit.t < best.t)) best = { win: w, ...hit };
  }
  return best;
}
function canvasPoint(hit) {
  const w = hit.win;
  return {
    px: (hit.lx / w.w + 0.5) * w.cw,
    py: (0.5 - hit.ly / w.h) * w.ch, // ly is up-positive; canvas y is down
    u: hit.lx / w.w + 0.5, v: hit.ly / w.h + 0.5,
  };
}
function titleButtonAt(win, px, py) {
  if (py > TITLE_H + 4) return null;
  const btns = ["close", "min", "flat"];
  for (let i = 0; i < 3; i++) {
    const bx = 26 + i * 26;
    if (Math.hypot(px - bx, py - TITLE_H / 2) < 14) return btns[i];
  }
  return null;
}

/* ================= input ================= */
let drag = null;
const pointers = new Map();
let pinch = null;
let toastTimer = null, zToastShown = false;
function toast(msg, ms) {
  const el = document.getElementById("toast");
  el.textContent = msg; el.classList.add("show");
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => el.classList.remove("show"), ms || 2600);
}
function pushZ(win, dz) {
  win.tz += dz; clampWin(win); win.dirty = true;
  if (!zToastShown && Math.abs(dz) > 0) {
    zToastShown = true;
    toast("⭐ That's the Z plane — you're pushing the window through depth!");
  }
}
function startDrag(e, sx, sy) {
  const hit = pick(sx, sy);
  const btn = e.button;
  if (hit) {
    const win = hit.win;
    focusWin(win);
    const { px, py } = canvasPoint(hit);
    const btnName = titleButtonAt(win, px, py);
    if (btnName && btn === 0) {
      if (btnName === "close") closeWin(win);
      else if (btnName === "min") toggleMinimize(win);
      else { win.tyaw = win.tpitch = win.troll = 0; win.dirty = true; toast("⟲ Faced the camera"); }
      return;
    }
    const inGrip = px > win.cw - 34 && py > win.ch - 34;
    const inTitle = py <= TITLE_H + 4;
    if (inGrip && btn === 0) {
      drag = { kind: "resize", win, startLx: hit.lx, startLy: hit.ly, w0: win.w, h0: win.h, moved: true };
    } else if (btn === 2) {
      drag = { kind: "rotate", win, lastX: sx, lastY: sy };
    } else if (btn === 1 || (e.shiftKey && btn === 0)) {
      drag = { kind: "z", win, lastY: sy };
    } else if (btn === 0 && (inTitle || e.altKey)) {
      beginMove(win, sx, sy, true);
    } else if (btn === 0) {
      /* body click: focus now, promote to move-drag past a small threshold */
      if (win.type === "terminal") terminalTypingWin = win;
      drag = { kind: "pending", win, x0: sx, y0: sy };
      beginMove(win, sx, sy, false);
    }
    if (drag) { drag.win.dragging = true; }
  } else {
    if (btn === 2) drag = { kind: "pan", lastX: sx, lastY: sy };
    else if (btn === 0 || btn === 1) drag = { kind: "orbit", lastX: sx, lastY: sy };
  }
  if (drag) canvas.setPointerCapture && e.pointerId !== undefined && canvas.setPointerCapture(e.pointerId);
}
function beginMove(win, sx, sy, immediate) {
  const { ro, rd } = rayFromScreen(sx, sy);
  const p0 = rayPlaneZ(ro, rd, win.tz);
  drag = {
    kind: immediate ? "move" : "pending", win,
    off: p0 ? [win.tx - p0[0], win.ty - p0[1]] : [0, 0],
    x0: sx, y0: sy,
  };
  win.dragging = true;
}
function onDragMove(sx, sy) {
  if (!drag) return;
  const d = drag, w = d.win;
  if (d.kind === "pending") {
    if (Math.hypot(sx - d.x0, sy - d.y0) < 6) return;
    d.kind = "move";
  }
  if (d.kind === "move") {
    const { ro, rd } = rayFromScreen(sx, sy);
    const p = rayPlaneZ(ro, rd, w.tz);
    if (p) { w.tx = p[0] + d.off[0]; w.ty = p[1] + d.off[1]; clampWin(w); }
  } else if (d.kind === "z") {
    pushZ(w, (d.lastY - sy) * 2.2); d.lastY = sy;
  } else if (d.kind === "rotate") {
    w.tyaw = clamp(w.tyaw + (sx - d.lastX) * 0.006, -1.35, 1.35);
    w.tpitch = clamp(w.tpitch + (sy - d.lastY) * 0.006, -1.35, 1.35);
    d.lastX = sx; d.lastY = sy;
  } else if (d.kind === "resize") {
    const { ro, rd } = rayFromScreen(sx, sy);
    const hit = raycastWin(w, ro, rd);
    if (hit) {
      w.w = clamp(d.w0 + (hit.lx - d.startLx) * 2, 300, 1400);
      w.h = clamp(d.h0 - (hit.ly - d.startLy) * 2, 200, 1000);
      rescaleCanvas(w);
    }
  } else if (d.kind === "orbit") {
    cam.yaw -= (sx - d.lastX) * 0.005;
    cam.pitch = clamp(cam.pitch + (sy - d.lastY) * 0.005, -1.25, 1.25);
    d.lastX = sx; d.lastY = sy;
  } else if (d.kind === "pan") {
    const b = camBasis(cam), s = cam.dist / 900;
    cam.pivot = vAdd(cam.pivot, vAdd(vScale(b.right, -(sx - d.lastX) * s), vScale(b.up, (sy - d.lastY) * s)));
    cam.pivot = [clamp(cam.pivot[0], -1200, 1200), clamp(cam.pivot[1], -800, 800), 0];
    d.lastX = sx; d.lastY = sy;
  }
}
function rescaleCanvas(w) {
  w.cw = Math.round(w.w); w.ch = Math.round(w.h);
  w.canvas.width = w.cw; w.canvas.height = w.ch;
  w.dirty = true;
}
function endDrag() {
  if (drag && drag.win) drag.win.dragging = false;
  drag = null; pinch = null;
}
function pointerPos(e) {
  const r = canvas.getBoundingClientRect();
  return { x: (e.clientX - r.left) * (viewW / r.width), y: (e.clientY - r.top) * (viewH / r.height) };
}
canvas.addEventListener("contextmenu", (e) => e.preventDefault());
canvas.addEventListener("pointerdown", (e) => {
  camTween = null;
  const p = pointerPos(e);
  pointers.set(e.pointerId, p);
  if (pointers.size === 2) {
    const [a, b] = [...pointers.values()];
    const hit = pick(p.x, p.y);
    pinch = {
      d0: Math.hypot(a.x - b.x, a.y - b.y),
      win: hit ? hit.win : (drag && drag.win) || null,
      z0: hit ? hit.win.tz : null,
      dist0: cam.dist,
    };
    if (pinch.win) { pinch.win.dragging = true; focusWin(pinch.win); }
    return;
  }
  if (pointers.size === 1) startDrag(e, p.x, p.y);
});
canvas.addEventListener("pointermove", (e) => {
  const p = pointerPos(e);
  pointers.set(e.pointerId, p);
  if (pinch && pointers.size >= 2) {
    const [a, b] = [...pointers.values()];
    const d = Math.hypot(a.x - b.x, a.y - b.y);
    if (pinch.win) { pinch.win.tz = pinch.z0 + (d - pinch.d0) * 3.0; clampWin(pinch.win); pinch.win.dirty = true; }
    else cam.dist = clamp(pinch.dist0 * pinch.d0 / Math.max(d, 1), 900, 4200);
    return;
  }
  if (drag) { onDragMove(p.x, p.y); canvas.style.cursor = "grabbing"; return; }
  // hover cursor + grip highlight
  const hit = pick(p.x, p.y);
  let cursor = "default";
  let gripWin = null;
  if (hit) {
    const cp = canvasPoint(hit);
    if (titleButtonAt(hit.win, cp.px, cp.py)) cursor = "pointer";
    else if (cp.px > hit.win.cw - 34 && cp.py > hit.win.ch - 34) { cursor = "nwse-resize"; gripWin = hit.win; }
    else if (cp.py <= TITLE_H + 4) cursor = "grab";
  }
  windows.forEach((w) => {
    const on = w === gripWin;
    if (w.gripHover !== on) { w.gripHover = on; w.dirty = true; }
  });
  canvas.style.cursor = cursor;
});
const releasePointer = (e) => { pointers.delete(e.pointerId); if (pointers.size < 2) pinch = null; if (!pointers.size) endDrag(); };
canvas.addEventListener("pointerup", releasePointer);
canvas.addEventListener("pointercancel", releasePointer);

/* wheel: THE killer gesture. Over a window (or while holding one) it
 * pushes/pulls that window through Z. On empty space it dollies the camera. */
canvas.addEventListener("wheel", (e) => {
  e.preventDefault();
  camTween = null;
  const p = pointerPos(e);
  const dz = -e.deltaY * 1.35;
  const held = drag && drag.win;
  if (held) { pushZ(held, dz); return; }
  const hit = pick(p.x, p.y);
  if (hit) { pushZ(hit.win, dz); }
  else { cam.dist = clamp(cam.dist * Math.exp(e.deltaY * 0.0011), 900, 4200); }
}, { passive: false });

canvas.addEventListener("dblclick", (e) => {
  const p = pointerPos(e);
  const hit = pick(p.x, p.y);
  if (hit) {
    hit.win.tyaw = hit.win.tpitch = hit.win.troll = 0;
    toast("⟲ Faced the camera");
  } else resetCamera();
});

/* keyboard */
function terminalKey(win, e) {
  if (e.key === "Enter") {
    const cmd = win.termInput.trim();
    win.termLines.push(`visitor@dive:~$ ${win.termInput}`);
    win.termInput = "";
    if (cmd === "") { /* just a new prompt */ }
    else if (cmd === "help") win.termLines.push("  help · spawn · clear · dive · exit", "  (or use your mouse: scroll = Z!)", "");
    else if (cmd === "spawn") { const nw = spawnWindow(["terminal", "editor", "browser", "photos", "music"][Math.floor(Math.random() * 5)]); win.termLines.push(`spawned: ${nw.title} — go push it around.`); }
    else if (cmd === "clear") win.termLines = [];
    else if (cmd === "dive") win.termLines.push("      ~ ~~  dive!  ~~ ~", "   \\  ~~~  the windows here swim in 3D  ~~~  /", "    \\____    drag · scroll(Z) · rotate    ____/", "");
    else if (cmd === "exit") { closeWin(win); return; }
    else win.termLines.push(`dive: command not found: ${cmd.split(" ")[0]} — try 'help'`);
    win.termLines.push("");
  } else if (e.key === "Backspace") {
    win.termInput = win.termInput.slice(0, -1);
  } else if (e.key.length === 1 && !e.ctrlKey && !e.metaKey) {
    win.termInput += e.key;
  } else return false;
  win.dirty = true;
  return true;
}
window.addEventListener("keydown", (e) => {
  const f = getWin(focusedId);
  const typingInSlider = document.activeElement && document.activeElement.type === "range";
  if (f && f.type === "terminal" && terminalTypingWin === f && !e.ctrlKey && !e.metaKey && !typingInSlider &&
      (e.key.length === 1 || e.key === "Enter" || e.key === "Backspace") &&
      !(e.key === "Tab")) {
    if (terminalKey(f, e)) { e.preventDefault(); return; }
  }
  const step = e.shiftKey ? 130 : 30;
  switch (e.key) {
    case "Tab": {
      e.preventDefault();
      if (windows.length) {
        const i = Math.max(0, windows.findIndex((w) => w.id === focusedId));
        const nx = windows[(i + (e.shiftKey ? -1 : 1) + windows.length) % windows.length];
        if (nx.minimized) toggleMinimize(nx);
        focusWin(nx);
      }
      break;
    }
    case "ArrowLeft": if (f) { f.tx -= step; clampWin(f); } e.preventDefault(); break;
    case "ArrowRight": if (f) { f.tx += step; clampWin(f); } e.preventDefault(); break;
    case "ArrowUp": if (f) { f.ty += step; clampWin(f); } e.preventDefault(); break;
    case "ArrowDown": if (f) { f.ty -= step; clampWin(f); } e.preventDefault(); break;
    case "PageUp": if (f) pushZ(f, step * 2.2); e.preventDefault(); break;
    case "PageDown": if (f) pushZ(f, -step * 2.2); e.preventDefault(); break;
    case "Delete": case "Backspace": if (f) closeWin(f); break;
    case "e": case "E": if (f) pushZ(f, 90); break;
    case "q": case "Q": if (f) pushZ(f, -90); break;
    case "[": if (f) f.tyaw = clamp(f.tyaw - 0.14, -1.35, 1.35); break;
    case "]": if (f) f.tyaw = clamp(f.tyaw + 0.14, -1.35, 1.35); break;
    case "r": case "R": if (f) { f.tyaw = f.tpitch = f.troll = 0; toast("⟲ Faced the camera"); } break;
    case "f": case "F": cascade(); break;
    case "g": case "G": gridArrange(); break;
    case "n": case "N": spawnWindow(nextType()); break;
    case "0": resetCamera(); break;
    case "Escape": resetCamera(); break;
    case " ": if (f) { f.tx *= 0.3; f.ty *= 0.3; pushZ(f, 350); toast("🚀 Pulled to the front"); } e.preventDefault(); break;
  }
});

/* ================= camera / arrangements ================= */
function resetCamera() {
  camTween = {
    t: 0, dur: 0.65,
    from: { yaw: cam.yaw, pitch: cam.pitch, dist: cam.dist, pivot: [...cam.pivot] },
  };
  toast("⟲ Camera reset");
}
function cascade() {
  windows.forEach((w, i) => {
    if (w.minimized) return;
    w.tx = -640 + i * 300; w.ty = 280 - i * 190; w.tz = -520 + i * 300;
    w.tyaw = -0.55 + i * 0.16; w.tpitch = 0.06; w.troll = (i % 2 ? -1 : 1) * 0.05;
    clampWin(w); w.dirty = true;
  });
  toast("🌊 Cascaded through depth");
}
function gridArrange() {
  const vis = windows.filter((w) => !w.minimized);
  const cols = Math.ceil(Math.sqrt(vis.length)) || 1;
  vis.forEach((w, i) => {
    const c = i % cols, r = Math.floor(i / cols);
    const rows = Math.ceil(vis.length / cols);
    w.tx = (c - (cols - 1) / 2) * 640;
    w.ty = ((rows - 1) / 2 - r) * 450;
    w.tz = (i % 2 ? 160 : -260);
    w.tyaw = w.tpitch = w.troll = 0;
    clampWin(w); w.dirty = true;
  });
  toast("▦ Gridded — still floating at two depths");
}
const TYPE_CYCLE = ["terminal", "editor", "browser", "photos", "music"];
let typeIdx = 0;
const nextType = () => TYPE_CYCLE[typeIdx++ % TYPE_CYCLE.length];

/* ================= UI: dock / panel / buttons ================= */
const dockEl = document.getElementById("dock");
function rebuildDock() {
  dockEl.innerHTML = "";
  windows.forEach((w) => {
    const b = document.createElement("button");
    b.className = "dock-btn" + (w.id === focusedId ? " focused" : "") + (w.minimized ? " minimized" : "");
    b.innerHTML = `<span>${WIN_TYPES[w.type].icon}</span><span>${w.title.split(" — ")[0]}</span>`;
    b.title = `${w.title} · Z ${Math.round(w.tz)} — click to focus / minimize`;
    b.onclick = () => {
      if (w.id === focusedId && !w.minimized) toggleMinimize(w);
      else { if (w.minimized) toggleMinimize(w); focusWin(w); }
    };
    dockEl.appendChild(b);
  });
}
const panel = {
  name: document.getElementById("panelName"), body: document.getElementById("panelBody"),
  info: document.getElementById("panelInfo"),
  s: {}, v: {},
};
["Z", "X", "Y", "Yaw", "Pitch", "Roll"].forEach((k) => {
  panel.s[k] = document.getElementById("s" + k);
  panel.v[k] = document.getElementById("v" + k);
});
let panelForId = null;
function syncPanel(force) {
  const f = getWin(focusedId);
  if (!f) {
    panel.name.textContent = "none — click a window";
    panel.body.hidden = true; panelForId = null;
    return;
  }
  if (panelForId !== f.id || force) {
    panel.name.textContent = `${WIN_TYPES[f.type].icon} ${f.title}`;
    panel.body.hidden = false; panelForId = f.id;
    ["Z", "X", "Y", "Yaw", "Pitch", "Roll"].forEach((k) => { panel.s[k].disabled = f.minimized; });
  }
  if (document.activeElement !== panel.s.Z) panel.s.Z.value = Math.round(f.tz);
  if (document.activeElement !== panel.s.X) panel.s.X.value = Math.round(f.tx);
  if (document.activeElement !== panel.s.Y) panel.s.Y.value = Math.round(f.ty);
  if (document.activeElement !== panel.s.Yaw) panel.s.Yaw.value = Math.round(f.tyaw / DEG);
  if (document.activeElement !== panel.s.Pitch) panel.s.Pitch.value = Math.round(f.tpitch / DEG);
  if (document.activeElement !== panel.s.Roll) panel.s.Roll.value = Math.round(f.troll / DEG);
  panel.v.Z.textContent = Math.round(f.tz);
  panel.v.X.textContent = Math.round(f.tx);
  panel.v.Y.textContent = Math.round(f.ty);
  panel.v.Yaw.textContent = Math.round(f.tyaw / DEG) + "°";
  panel.v.Pitch.textContent = Math.round(f.tpitch / DEG) + "°";
  panel.v.Roll.textContent = Math.round(f.troll / DEG) + "°";
  // screen-space footprint, so you can see what Z really does
  const cs = [[-0.5, 0.5], [0.5, 0.5], [0.5, -0.5], [-0.5, -0.5]].map(([ux, uy]) => {
    const p = applyRot([ux * f.w, uy * f.h, 0], f);
    return projectPoint([f.x + p[0], f.y + p[1], f.z + p[2]]);
  }).filter(Boolean);
  if (cs.length === 4) {
    const xs = cs.map((c) => c.x), ys = cs.map((c) => c.y);
    const sw = Math.max(...xs) - Math.min(...xs), sh = Math.max(...ys) - Math.min(...ys);
    const info = `<b>on screen:</b> ${Math.round(Math.min(...xs))}, ${Math.round(Math.min(...ys))} · ${Math.round(sw)}×${Math.round(sh)} px<br><b>depth from camera:</b> ${Math.round(winDepth(f))} units`;
    if (panel.info.innerHTML !== info) panel.info.innerHTML = info;
  }
}
panel.s.Z.addEventListener("input", () => { const f = getWin(focusedId); if (f) { f.tz = +panel.s.Z.value; clampWin(f); } });
panel.s.X.addEventListener("input", () => { const f = getWin(focusedId); if (f) { f.tx = +panel.s.X.value; clampWin(f); } });
panel.s.Y.addEventListener("input", () => { const f = getWin(focusedId); if (f) { f.ty = +panel.s.Y.value; clampWin(f); } });
panel.s.Yaw.addEventListener("input", () => { const f = getWin(focusedId); if (f) f.tyaw = +panel.s.Yaw.value * DEG; });
panel.s.Pitch.addEventListener("input", () => { const f = getWin(focusedId); if (f) f.tpitch = +panel.s.Pitch.value * DEG; });
panel.s.Roll.addEventListener("input", () => { const f = getWin(focusedId); if (f) f.troll = +panel.s.Roll.value * DEG; });
document.getElementById("btnCloser").onclick = () => { const f = getWin(focusedId); if (f) pushZ(f, 280); };
document.getElementById("btnFarther").onclick = () => { const f = getWin(focusedId); if (f) pushZ(f, -280); };
document.getElementById("btnFlat").onclick = () => { const f = getWin(focusedId); if (f) { f.tyaw = f.tpitch = f.troll = 0; toast("⟲ Faced the camera"); } };
document.querySelectorAll("#panel input[type=range]").forEach((el) => {
  el.addEventListener("pointerup", () => el.blur());
  el.addEventListener("change", () => el.blur());
});
document.getElementById("btnCloseWin").onclick = () => { const f = getWin(focusedId); if (f) closeWin(f); };
document.getElementById("btnCascade").onclick = cascade;
document.getElementById("btnGrid").onclick = gridArrange;
document.getElementById("btnFlatAll").onclick = () => { windows.forEach((w) => { w.tyaw = w.tpitch = w.troll = 0; }); toast("⟲ Everything faces you now"); };
document.getElementById("btnCam").onclick = resetCamera;
const spawnMenu = document.getElementById("spawnMenu");
document.getElementById("btnNew").onclick = (e) => { e.stopPropagation(); spawnMenu.hidden = !spawnMenu.hidden; };
spawnMenu.querySelectorAll("[data-spawn]").forEach((b) => {
  b.onclick = () => { spawnMenu.hidden = true; const w = spawnWindow(b.dataset.spawn); toast(`✨ Spawned ${w.title} — scroll while dragging to move it in Z`); };
});
window.addEventListener("pointerdown", (e) => {
  if (!spawnMenu.hidden && !e.target.closest(".menu-wrap")) spawnMenu.hidden = true;
});

/* ================= scene + render loop ================= */
spawnWindow("terminal", { x: -430, y: 150, z: 300 });
spawnWindow("editor", { x: -210, y: -150, z: -180, yaw: -0.32 });
spawnWindow("browser", { x: 470, y: 170, z: -520, yaw: 0.38, pitch: -0.10 });
spawnWindow("photos", { x: 390, y: -210, z: 40, yaw: 0.18, roll: -0.07 });
// settle instantly into the composed scene (the spawn tween is for later windows)
windows.forEach((w) => { w.x = w.tx; w.y = w.ty; w.z = w.tz; w.yaw = w.tyaw; w.pitch = w.tpitch; w.roll = w.troll; w.opacity = 1; w.dirty = true; });

function resize() {
  const dpr = Math.min(window.devicePixelRatio || 1, 2);
  viewW = Math.floor(window.innerWidth * dpr);
  viewH = Math.floor(window.innerHeight * dpr);
  if (canvas.width !== viewW || canvas.height !== viewH) {
    canvas.width = viewW; canvas.height = viewH;
  }
  gl.viewport(0, 0, viewW, viewH);
}
window.addEventListener("resize", resize);
resize();

gl.enable(gl.BLEND);
gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
gl.enable(gl.DEPTH_TEST);
gl.disable(gl.CULL_FACE);

let lastT = performance.now(), blinkTick = 0, musicTick = 0;
function frame(now) {
  requestAnimationFrame(frame);
  let dt = (now - lastT) / 1000; lastT = now;
  dt = clamp(dt, 0.0001, 0.05);

  // camera tween (reset)
  if (camTween) {
    camTween.t += dt;
    const u = clamp(camTween.t / camTween.dur, 0, 1);
    const e = u * u * (3 - 2 * u);
    cam.yaw = lerp(camTween.from.yaw, CAM_HOME.yaw, e);
    cam.pitch = lerp(camTween.from.pitch, CAM_HOME.pitch, e);
    cam.dist = lerp(camTween.from.dist, CAM_HOME.dist, e);
    cam.pivot = camTween.from.pivot.map((v, i) => lerp(v, 0, e));
    if (u >= 1) camTween = null;
  }
  cam.pitch = clamp(cam.pitch, -1.25, 1.25);
  cam.yaw = clamp(cam.yaw, -2.4, 2.4); // never swing behind the back wall
  cam.dist = clamp(cam.dist, 900, 4200);

  for (const w of windows) updateWin(w, dt);

  // periodic redraws: terminal cursor blink + music equalizer
  const blink = Math.floor(now / 530);
  if (blink !== blinkTick) {
    blinkTick = blink;
    windows.forEach((w) => { if (w.type === "terminal" && !w.minimized) w.dirty = true; });
  }
  if (now - musicTick > 130) {
    musicTick = now;
    windows.forEach((w) => { if (w.type === "music" && !w.minimized && w.opacity > 0.05) w.dirty = true; });
  }
  for (const w of windows) if (w.dirty && w.opacity > 0.01) redrawWin(w, now);

  // ---- draw ----
  const b = camBasis(cam);
  gl.clearColor(0.027, 0.051, 0.094, 1);
  gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);
  const proj = mPerspective(cam.fov * DEG, viewW / viewH, 10, 12000);
  const view = mLookAt(b.eye, cam.pivot, [0, 1, 0]);
  VP = mMul(proj, view);

  // backdrop wall + floor (spatial anchors)
  let m = mMul(mTranslate([0, 0, -1400]), mScale(9000, 5200, 1));
  drawQuad(m, { tex: gridTex, color: [0.85, 0.95, 1.1, 1], fog: 0.25, unlit: 0 });
  const floorM = mMul(mTranslate([0, -1000, -300]),
    mMul(mRotX(-Math.PI / 2), mScale(9000, 2600, 1)));
  drawQuad(floorM, { tex: gridTex, color: [0.42, 0.5, 0.62, 1], fog: 0.35, unlit: 0 });

  // home-plane rectangle (z = 0) — where flat 2D desktops live
  {
    const x = 1700, y = 950, z = 0;
    drawLines([
      -x, y, z, x, y, z,   x, y, z, x, -y, z,   x, -y, z, -x, -y, z,   -x, -y, z, -x, y, z,
    ], [0.34, 0.9, 1.0, 0.16]);
  }

  // soft shadows on the back wall
  for (const w of windows) {
    if (w.minimized || w.opacity < 0.03) continue;
    const depthK = clamp((w.z + 1400) / 2600, 0.18, 1);
    const sm = mMul(mTranslate([w.x * 1.22 + 26, w.y * 1.22 - 20, -1385]),
      mScale(w.w * (1.25 + (1 - depthK) * 0.5), w.h * (1.25 + (1 - depthK) * 0.5), 1));
    drawQuad(sm, { tex: shadowTex, color: [0, 0, 0, 0.5 * depthK * w.opacity], fog: 0, unlit: 1 });
  }

  // windows far → near
  const ordered = [...windows].sort((a, b2) => winDepth(b2) - winDepth(a));
  for (const w of ordered) {
    if (w.minimized || w.opacity < 0.02) continue;
    if (winDepth(w) <= 0) continue;
    const fog = clamp((winDepth(w) - 1300) / 3200, 0, 0.5);
    const focused = w.id === focusedId;
    if (focused) {
      const pulse = 0.16 + 0.06 * Math.sin(now / 280);
      drawQuad(modelMatrix(w, 30, 30, -6), { color: [0.34, 0.9, 1, pulse * w.opacity], fog: 0, unlit: 1 });
    }
    drawQuad(modelMatrix(w, focused ? 9 : 5, focused ? 9 : 5, -3), {
      color: focused ? [0.34, 0.9, 1, w.opacity] : [0.45, 0.55, 0.68, 0.9 * w.opacity], fog, unlit: 0,
    });
    drawQuad(modelMatrix(w, 0, 0, 0), { tex: w.tex, color: [1, 1, 1, w.opacity], fog, unlit: 0 });
  }

  // focused window's depth guide: a beam back to the wall + drop line to the floor
  const f = getWin(focusedId);
  if (f && !f.minimized && f.opacity > 0.05) {
    const n = applyRot([0, 0, 1], f);
    const front = vAdd([f.x, f.y, f.z], vScale(n, 14));
    const bot = applyRot([0, -0.5, 0], f);
    const bottom = vAdd([f.x, f.y, f.z], vScale(bot, f.h));
    drawLines([
      front[0], front[1], front[2], f.x, f.y, -1390,
      bottom[0], bottom[1], bottom[2], bottom[0], -995, bottom[2],
      f.x - 42, f.y, 0, f.x + 42, f.y, 0,
      f.x, f.y - 42, 0, f.x, f.y + 42, 0,
    ], [0.34, 0.9, 1.0, 0.5]);
  }

  syncPanel(false);
}
requestAnimationFrame(frame);
setTimeout(() => toast("🌊 Drag a window — then SCROLL while holding it. That's Z."), 700);
