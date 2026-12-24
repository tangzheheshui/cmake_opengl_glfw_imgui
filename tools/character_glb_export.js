#!/usr/bin/env node
//
// character_glb_export.js -- 参数化骨骼人物 → GLB 导出（Node 无头运行，无浏览器依赖）
//
// 生成逻辑提取自 tools/character-rigged.html（交互预览 + 手动下载版），
// 两份需同步维护：改骨架/几何/动画时两处都要改。
//
// 与 HTML 版 buildGLB 的差异（均来自引擎加载契约，见 src/render/model/）：
//   1. 动画顺序 Walk 在前：引擎 processAnimation 只取第一个动画
//   2. 每根受动画影响的骨骼都带平移通道（恒值 = 骨骼静止偏移）：
//      引擎 NodeAnim::getMat4AtTick = T*R，一旦节点挂了通道就整体替换
//      rest 变换，缺平移通道会丢骨骼偏移 → 骨架塌缩
//   3. 按顶点色拆 primitive，每色一个材质（baseColorFactor）：
//      引擎不读 COLOR_0 顶点色，颜色必须走材质 diffuse
//
// 用法：node tools/character_glb_export.js [输出路径]
//   默认输出 res/model/character_rigged.glb
//
'use strict';

const fs = require('fs');
const path = require('path');

/* ================= 数学工具 ================= */
function norm3(v) { var l = Math.hypot(v[0], v[1], v[2]) || 1; return [v[0]/l, v[1]/l, v[2]/l]; }
function clamp01(v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
function qAxis(x, y, z, a) { var s = Math.sin(a / 2); return [x*s, y*s, z*s, Math.cos(a / 2)]; }
function qx(a) { return qAxis(1, 0, 0, a); }
function qy(a) { return qAxis(0, 1, 0, a); }
function qz(a) { return qAxis(0, 0, 1, a); }
function qMul(a, b) {
  return [
    a[3]*b[0] + a[0]*b[3] + a[1]*b[2] - a[2]*b[1],
    a[3]*b[1] - a[0]*b[2] + a[1]*b[3] + a[2]*b[0],
    a[3]*b[2] + a[0]*b[1] - a[1]*b[0] + a[2]*b[3],
    a[3]*b[3] - a[0]*b[0] - a[1]*b[1] - a[2]*b[2]
  ];
}
function mMul(a, b) {
  var o = new Array(16);
  for (var c = 0; c < 4; c++) for (var r = 0; r < 4; r++) {
    o[c*4+r] = a[r]*b[c*4] + a[4+r]*b[c*4+1] + a[8+r]*b[c*4+2] + a[12+r]*b[c*4+3];
  }
  return o;
}
function mFromQP(q, p) {
  var x = q[0], y = q[1], z = q[2], w = q[3];
  var x2 = x+x, y2 = y+y, z2 = z+z;
  var xx = x*x2, xy = x*y2, xz = x*z2, yy = y*y2, yz = y*z2, zz = z*z2;
  var wx = w*x2, wy = w*y2, wz = w*z2;
  return [
    1-(yy+zz), xy+wz,     xz-wy,     0,
    xy-wz,     1-(xx+zz), yz+wx,     0,
    xz+wy,     yz-wx,     1-(xx+yy), 0,
    p[0],      p[1],      p[2],      1
  ];
}
function mTranslate(p) { return [1,0,0,0, 0,1,0,0, 0,0,1,0, p[0],p[1],p[2],1]; }

/* ================= 骨架（世界坐标静止姿态，单位米） ================= */
var BONES = [
  { name: 'hips',      parent: -1, pos: [0, 0.95, 0] },
  { name: 'spine',     parent: 0,  pos: [0, 1.20, 0] },
  { name: 'chest',     parent: 1,  pos: [0, 1.45, 0] },
  { name: 'head',      parent: 2,  pos: [0, 1.66, 0] },
  { name: 'upperArmL', parent: 2,  pos: [ 0.24, 1.58, 0] },
  { name: 'foreArmL',  parent: 4,  pos: [ 0.24, 1.30, 0] },
  { name: 'handL',     parent: 5,  pos: [ 0.24, 1.04, 0] },
  { name: 'upperArmR', parent: 2,  pos: [-0.24, 1.58, 0] },
  { name: 'foreArmR',  parent: 7,  pos: [-0.24, 1.30, 0] },
  { name: 'handR',     parent: 8,  pos: [-0.24, 1.04, 0] },
  { name: 'thighL',    parent: 0,  pos: [ 0.105, 0.92, 0] },
  { name: 'shinL',     parent: 10, pos: [ 0.105, 0.50, 0] },
  { name: 'footL',     parent: 11, pos: [ 0.105, 0.07, 0] },
  { name: 'thighR',    parent: 0,  pos: [-0.105, 0.92, 0] },
  { name: 'shinR',     parent: 13, pos: [-0.105, 0.50, 0] },
  { name: 'footR',     parent: 14, pos: [-0.105, 0.07, 0] }
];
var NB = BONES.length;
var BONE = {};
BONES.forEach(function (b, i) { BONE[b.name] = i; });

/* ================= 网格数据（每顶点最多 4 个骨骼权重） ================= */
var MESH = { pos: [], col: [], jnt: [], wgt: [], idx: [], nrm: null };
var COL = {
  skin:   [0.96, 0.81, 0.69],
  hair:   [0.15, 0.10, 0.07],
  eye:    [0.08, 0.07, 0.07],
  brow:   [0.19, 0.13, 0.09],
  lips:   [0.74, 0.45, 0.42],
  shirt:  [0.23, 0.44, 0.78],
  shirtD: [0.16, 0.33, 0.62],
  pants:  [0.16, 0.19, 0.27],
  shoe:   [0.94, 0.95, 0.97]
};

/* PBR 参数（按部位）：写入 GLB 材质的 pbrMetallicRoughness 因子。
   皮肤/布料粗糙高反射弱，眼睛/头发/鞋面更光滑。引擎 model_load 目前取默认值，
   读取 AI_MATKEY_METALLIC_FACTOR/ROUGHNESS_FACTOR 后即可生效。 */
var PART_PBR = {
  skin:   { metallic: 0.00, roughness: 0.50 },
  hair:   { metallic: 0.00, roughness: 0.32 },
  eye:    { metallic: 0.00, roughness: 0.10 },
  brow:   { metallic: 0.00, roughness: 0.50 },
  lips:   { metallic: 0.00, roughness: 0.28 },
  shirt:  { metallic: 0.00, roughness: 0.90 },
  shirtD: { metallic: 0.00, roughness: 0.90 },
  pants:  { metallic: 0.00, roughness: 0.85 },
  shoe:   { metallic: 0.10, roughness: 0.25 }
};

function addVert(p, col, w) {
  MESH.pos.push(p[0], p[1], p[2]);
  MESH.col.push(col[0], col[1], col[2]);
  var arr = (typeof w === 'function') ? w(p) : (typeof w === 'number' ? [[w, 1]] : w);
  var sum = 0, k;
  for (k = 0; k < arr.length; k++) sum += arr[k][1];
  if (!(sum > 0)) sum = 1;
  for (k = 0; k < 4; k++) {
    if (k < arr.length && arr[k][1] > 1e-6) { MESH.jnt.push(arr[k][0]); MESH.wgt.push(arr[k][1] / sum); }
    else { MESH.jnt.push(0); MESH.wgt.push(0); }
  }
  return MESH.pos.length / 3 - 1;
}

/* ---------- 蒙皮权重函数（按位置平滑过渡） ---------- */
function wTorso(p) {
  var y = p[1];
  var tC = clamp01((y - 1.26) / 0.16);
  var tH = clamp01((1.12 - y) / 0.14);
  return [[BONE.hips, tH], [BONE.spine, (1 - tH) * (1 - tC)], [BONE.chest, (1 - tH) * tC]];
}
function makeArmW(bU, bF, bHa, bC) {
  /* 蒙皮拉伸优化（数值回归 tests/model_skin_check.py，与 character-rigged.html 同步）：
     - 肩部不与胸混合：挥手右上臂举 -132° 时肩带剪切峰值 2.30 → 1.16（「胳膊断了」的根源），
       肩缝靠三角肌补环（内收斜坡）与躯干的几何重叠隐藏
     - 肘过渡带加宽 1.20~1.36 摊薄剪切梯度（Walk 1.37 → 1.11） */
  return function (p) {
    var y = p[1];
    var tU = clamp01((y - 1.20) / 0.16);
    var tHa = clamp01((1.09 - y) / 0.07);
    var a = 1 - tU;
    return [[bU, tU], [bF, a * (1 - tHa)], [bHa, a * tHa]];
  };
}
function makeLegW(bHips, bTh, bSh, bFt) {
  /* 蒙皮拉伸优化（数值回归见 tests/model_skin_check.py，与 character-rigged.html 同步）：
     - 踝部不混合：裤管全归小腿、鞋全归脚（混合时踝部边拉伸峰值 1.82 → 1.00）
     - 膝/髋过渡带加宽摊薄剪切梯度：膝 0.43~0.57、髋 0.85~0.95，勿改窄 */
  return function (p) {
    var y = p[1];
    var tH = clamp01((y - 0.85) / 0.10);
    var tS = clamp01((0.57 - y) / 0.14);
    var a = 1 - tH;
    return [[bHips, tH], [bTh, a * (1 - tS)], [bSh, a * tS]];
  };
}
function wNeck(p) {
  var t = clamp01((p[1] - 1.60) / 0.07);
  return [[BONE.chest, 1 - t], [BONE.head, t]];
}

/* ---------- 几何体：椭球 ---------- */
function addSphere(c, r, segU, segV, col, w) {
  var base = MESH.pos.length / 3;
  for (var i = 0; i <= segV; i++) {
    var phi = -Math.PI / 2 + Math.PI * i / segV;
    var cp = Math.cos(phi), sp = Math.sin(phi);
    for (var j = 0; j <= segU; j++) {
      var th = j / segU * Math.PI * 2;
      addVert([c[0] + r[0]*cp*Math.cos(th), c[1] + r[1]*sp, c[2] + r[2]*cp*Math.sin(th)], col, w);
    }
  }
  for (var i = 0; i < segV; i++) {
    for (var j = 0; j < segU; j++) {
      var a = base + i * (segU + 1) + j, b = a + (segU + 1);
      MESH.idx.push(a, b, a + 1, a + 1, b, b + 1);
    }
  }
}

/* ---------- 几何体：放样管（沿 Y 轴或 Z 轴，环形截面，可选端盖） ---------- */
function loft(rings, seg, mapFn, capStart, capEnd) {
  var base = MESH.pos.length / 3, i, j;
  for (i = 0; i < rings.length; i++) {
    for (j = 0; j < seg; j++) {
      addVert(mapFn(rings[i], j / seg * Math.PI * 2, false), rings[i].col, rings[i].w);
    }
  }
  for (i = 0; i < rings.length - 1; i++) {
    for (j = 0; j < seg; j++) {
      var j2 = (j + 1) % seg;
      var a0 = base + i * seg + j, b0 = base + i * seg + j2;
      var d0 = base + (i + 1) * seg + j, c0 = base + (i + 1) * seg + j2;
      MESH.idx.push(a0, d0, c0, a0, c0, b0);
    }
  }
  if (capStart) {
    var r0 = rings[0];
    var ci = addVert(mapFn(r0, 0, true), r0.col, r0.w);
    for (j = 0; j < seg; j++) MESH.idx.push(ci, base + j, base + (j + 1) % seg);
  }
  if (capEnd) {
    var last = (rings.length - 1) * seg;
    var rN = rings[rings.length - 1];
    var ci2 = addVert(mapFn(rN, 0, true), rN.col, rN.w);
    for (j = 0; j < seg; j++) MESH.idx.push(ci2, base + last + (j + 1) % seg, base + last + j);
  }
}
/* rings: { y, rx, rz, x(中心x偏移), z(中心z偏移), col, w } —— 按 y 升序 */
function loftY(rings, seg, capStart, capEnd) {
  loft(rings, seg, function (r, a, center) {
    var cx = r.x || 0, cz = r.z || 0;
    if (center) return [cx, r.y, cz];
    return [cx + r.rx * Math.cos(a), r.y, cz + r.rz * Math.sin(a)];
  }, capStart, capEnd);
}
/* rings: { z, rx, ry, x(中心x), y(中心y), col, w } —— 按 z 升序 */
function loftZ(rings, seg, capStart, capEnd) {
  loft(rings, seg, function (r, a, center) {
    var cx = r.x || 0, cy = r.y || 0;
    if (center) return [cx, cy, r.z];
    return [cx + r.rx * Math.cos(a), cy + r.ry * Math.sin(a), r.z];
  }, capStart, capEnd);
}

/* ================= 组装人物（放样曲面 + 平滑权重） ================= */
(function buildCharacter() {
  var P_ = COL.pants, S_ = COL.shirt, SK_ = COL.skin;

  /* ---- 躯干：骨盆 → 腰 → 胸 → 肩 → 颈根 ---- */
  loftY([
    { y: 0.860, rx: 0.158, rz: 0.104, col: P_, w: wTorso },
    { y: 0.900, rx: 0.176, rz: 0.113, col: P_, w: wTorso },
    { y: 0.960, rx: 0.178, rz: 0.115, col: P_, w: wTorso },
    { y: 1.020, rx: 0.164, rz: 0.107, col: P_, w: wTorso },
    { y: 1.020, rx: 0.164, rz: 0.107, col: S_, w: wTorso },
    { y: 1.100, rx: 0.148, rz: 0.100, col: S_, w: wTorso },
    { y: 1.200, rx: 0.150, rz: 0.100, col: S_, w: wTorso },
    { y: 1.265, rx: 0.159, rz: 0.106, col: S_, w: wTorso },
    { y: 1.330, rx: 0.171, rz: 0.114, col: S_, w: wTorso, z: 0.005 },
    { y: 1.420, rx: 0.180, rz: 0.118, col: S_, w: wTorso, z: 0.008 },
    { y: 1.500, rx: 0.182, rz: 0.112, col: S_, w: wTorso, z: 0.006 },
    { y: 1.545, rx: 0.168, rz: 0.100, col: S_, w: wTorso, z: 0.004 },
    { y: 1.585, rx: 0.138, rz: 0.088, col: S_, w: wTorso, z: 0.002 },
    { y: 1.612, rx: 0.098, rz: 0.070, col: S_, w: wTorso }
  ], 28, true, true);

  /* ---- 衣领 ---- */
  loftY([
    { y: 1.585, rx: 0.086, rz: 0.070, col: COL.shirtD, w: BONE.chest },
    { y: 1.612, rx: 0.068, rz: 0.060, col: COL.shirtD, w: BONE.chest },
    { y: 1.630, rx: 0.050, rz: 0.049, col: COL.shirtD, w: BONE.chest }
  ], 20, false, false);

  /* ---- 脖子 ---- */
  loftY([
    { y: 1.570, rx: 0.052, rz: 0.050, col: SK_, w: wNeck },
    { y: 1.640, rx: 0.048, rz: 0.046, col: SK_, w: wNeck },
    { y: 1.705, rx: 0.047, rz: 0.045, col: SK_, w: wNeck }
  ], 16, false, false);

  /* ---- 头部（带下颌、脸颊、额头轮廓） ---- */
  var HD = BONE.head;
  loftY([
    { y: 1.660, rx: 0.040, rz: 0.045, z: 0.012, col: SK_, w: HD },
    { y: 1.675, rx: 0.062, rz: 0.072, z: 0.014, col: SK_, w: HD },
    { y: 1.700, rx: 0.080, rz: 0.092, z: 0.012, col: SK_, w: HD },
    { y: 1.730, rx: 0.090, rz: 0.100, z: 0.008, col: SK_, w: HD },
    { y: 1.770, rx: 0.096, rz: 0.108, z: 0.004, col: SK_, w: HD },
    { y: 1.810, rx: 0.094, rz: 0.104, z: 0.000, col: SK_, w: HD },
    { y: 1.845, rx: 0.082, rz: 0.092, z: -0.004, col: SK_, w: HD },
    { y: 1.870, rx: 0.058, rz: 0.066, z: -0.006, col: SK_, w: HD },
    { y: 1.888, rx: 0.022, rz: 0.025, z: -0.006, col: SK_, w: HD }
  ], 24, true, true);

  /* ---- 头发 ---- */
  addSphere([0, 1.806, -0.012], [0.101, 0.092, 0.106], 20, 12, COL.hair, HD);

  /* ---- 五官 ---- */
  addSphere([0, 1.765, 0.103], [0.014, 0.026, 0.020], 10, 7, SK_, HD);              /* 鼻子 */
  addSphere([ 0.036, 1.793, 0.096], [0.0115, 0.0125, 0.010], 10, 7, COL.eye, HD);  /* 左眼 */
  addSphere([-0.036, 1.793, 0.096], [0.0115, 0.0125, 0.010], 10, 7, COL.eye, HD);  /* 右眼 */
  addSphere([ 0.037, 1.822, 0.087], [0.022, 0.0045, 0.008], 10, 6, COL.brow, HD);  /* 左眉 */
  addSphere([-0.037, 1.822, 0.087], [0.022, 0.0045, 0.008], 10, 6, COL.brow, HD);  /* 右眉 */
  addSphere([0, 1.722, 0.104], [0.020, 0.0042, 0.008], 10, 6, COL.lips, HD);       /* 嘴 */
  addSphere([ 0.096, 1.778, 0], [0.012, 0.026, 0.018], 10, 7, SK_, HD);            /* 左耳 */
  addSphere([-0.096, 1.778, 0], [0.012, 0.026, 0.018], 10, 7, SK_, HD);            /* 右耳 */

  /* ---- 手臂（连续管状：肩 → 上臂 → 肘 → 前臂 → 腕，含短袖袖口） ---- */
  [-1, 1].forEach(function (s) {
    var x = 0.24 * s;
    var bU = s > 0 ? BONE.upperArmL : BONE.upperArmR;
    var bF = s > 0 ? BONE.foreArmL : BONE.foreArmR;
    var bH = s > 0 ? BONE.handL : BONE.handR;
    var wA = makeArmW(bU, bF, bH, BONE.chest);
    var r = function (y, rad, col) { return { y: y, x: x, rx: rad, rz: rad, col: col, w: wA }; };
    var r2 = function (y, cx, rad, col) { return { y: y, x: cx * s, rx: rad, rz: rad, col: col, w: wA }; };
    loftY([
      /* 前臂皮肤（袖口以下） */
      r(1.035, 0.034, SK_),
      r(1.080, 0.040, SK_),
      r(1.140, 0.046, SK_),
      r(1.200, 0.052, SK_),
      r(1.260, 0.0515, SK_),
      r(1.320, 0.0525, SK_),
      r(1.380, 0.0545, SK_),
      /* 短袖：袖口在肘过渡带之上（y≥1.38 全 upperArm，摆臂/挥手刚性不拉伸），
         整段上臂+肩一块布料，摆臂不露缝 */
      r2(1.380, 0.240, 0.0570, S_),
      r2(1.430, 0.240, 0.0625, S_),
      r2(1.480, 0.240, 0.0650, S_),
      r2(1.520, 0.240, 0.0655, S_),
      r2(1.552, 0.2395, 0.0635, S_),
      /* 三角肌圆顶：内收收顶，最高点不超过肩线（突出收敛） */
      r2(1.570, 0.2360, 0.0585, S_),
      r2(1.586, 0.2280, 0.0475, S_),
      r2(1.598, 0.2150, 0.0330, S_)
    ], 18, true, true);
    /* 手掌 + 拇指 */
    addSphere([x, 0.985, 0.010], [0.036, 0.056, 0.046], 14, 9, SK_, bH);
    addSphere([x - 0.030 * s, 0.998, 0.030], [0.014, 0.030, 0.016], 10, 7, SK_, bH);
  });

  /* ---- 腿（连续管状：髋 → 大腿 → 膝 → 小腿 → 踝）+ 鞋 ---- */
  [-1, 1].forEach(function (s) {
    var x = 0.105 * s;
    var bT = s > 0 ? BONE.thighL : BONE.thighR;
    var bS = s > 0 ? BONE.shinL : BONE.shinR;
    var bF = s > 0 ? BONE.footL : BONE.footR;
    var wL = makeLegW(BONE.hips, bT, bS, bF);
    var r = function (y, rx, rz, cz) { return { y: y, x: x, rx: rx, rz: rz, z: cz || 0, col: P_, w: wL }; };
    loftY([
      r(0.070, 0.046, 0.050),
      r(0.105, 0.048, 0.053),
      r(0.200, 0.055, 0.060),
      r(0.320, 0.062, 0.067),
      r(0.420, 0.064, 0.070, -0.004),
      r(0.475, 0.060, 0.065),
      r(0.500, 0.058, 0.062),
      r(0.540, 0.062, 0.066),
      r(0.620, 0.070, 0.074),
      r(0.720, 0.078, 0.082),
      r(0.820, 0.083, 0.087),
      r(0.900, 0.082, 0.086),
      r(0.935, 0.070, 0.076)
    ], 20, true, true);
    /* 鞋：沿 Z 轴放样（后跟 → 鞋尖） */
    var zr = function (z, rx, ry, cy) { return { z: z, x: x, rx: rx, ry: ry, y: cy, col: COL.shoe, w: bF }; };
    loftZ([
      zr(-0.095, 0.026, 0.030, 0.040),
      zr(-0.070, 0.044, 0.042, 0.045),
      zr(-0.030, 0.052, 0.046, 0.047),
      zr( 0.010, 0.053, 0.044, 0.045),
      zr( 0.060, 0.052, 0.036, 0.037),
      zr( 0.110, 0.048, 0.028, 0.029),
      zr( 0.150, 0.038, 0.020, 0.023),
      zr( 0.178, 0.017, 0.011, 0.021)
    ], 16, true, true);
  });
})();

/* ---- 计算平滑顶点法线（面积加权累加） ---- */
(function computeNormals() {
  var N = MESH.pos.length / 3;
  var nrm = new Float32Array(N * 3);
  for (var i = 0; i < MESH.idx.length; i += 3) {
    var a = MESH.idx[i], b = MESH.idx[i + 1], c = MESH.idx[i + 2];
    var ax = MESH.pos[a*3], ay = MESH.pos[a*3+1], az = MESH.pos[a*3+2];
    var ux = MESH.pos[b*3] - ax, uy = MESH.pos[b*3+1] - ay, uz = MESH.pos[b*3+2] - az;
    var vx = MESH.pos[c*3] - ax, vy = MESH.pos[c*3+1] - ay, vz = MESH.pos[c*3+2] - az;
    var nx = uy*vz - uz*vy, ny = uz*vx - ux*vz, nz = ux*vy - uy*vx;
    nrm[a*3] += nx; nrm[a*3+1] += ny; nrm[a*3+2] += nz;
    nrm[b*3] += nx; nrm[b*3+1] += ny; nrm[b*3+2] += nz;
    nrm[c*3] += nx; nrm[c*3+1] += ny; nrm[c*3+2] += nz;
  }
  for (var i = 0; i < N; i++) {
    var x = nrm[i*3], y = nrm[i*3+1], z = nrm[i*3+2];
    var l = Math.hypot(x, y, z) || 1;
    nrm[i*3] = x / l; nrm[i*3+1] = y / l; nrm[i*3+2] = z / l;
  }
  MESH.nrm = nrm;
})();

var VTX_COUNT = MESH.pos.length / 3;
var TRI_COUNT = MESH.idx.length / 3;

/* ================= 动画片段（返回每根骨骼的局部四元数） ================= */
var CLIPS = {
  /* 走路：1 秒一个完整步态周期（原地踏步式）。
     引擎只取第一个动画，本文件 Walk 必须排在前（见 buildGLB 的 CLIP_ORDER） */
  walk: {
    name: 'Walk', duration: 1.0, fps: 24,
    pose: function (t) {
      var p = 2 * Math.PI * t;
      var s = Math.sin(p);
      var bendL = 0.55 * Math.max(0, Math.sin(p + 2.6));
      var bendR = 0.55 * Math.max(0, Math.sin(p + Math.PI + 2.6));
      var o = {};
      o.thighL = qx(-0.55 * s);
      o.thighR = qx(0.55 * s);
      o.shinL = qx(bendL);
      o.shinR = qx(bendR);
      o.footL = qx(0.55 * s - 0.8 * bendL);
      o.footR = qx(-0.55 * s - 0.8 * bendR);
      o.upperArmL = qx(0.42 * s);
      o.upperArmR = qx(-0.42 * s);
      o.foreArmL = qx(-0.30);
      o.foreArmR = qx(-0.30);
      o.spine = qy(-0.05 * s);
      o.chest = qy(0.10 * s);
      o.head = qy(-0.05 * s);
      o.hips = qMul(qy(0.04 * s), qz(0.015 * s));
      /* hipY 基线 0.965 / 振幅 0.012：数值回归实测鞋底最低 +0.004（不穿地）。
   旧值 0.95-0.03 会让相位 0.5（双腿直立+髋最低）时鞋底探到地下一 29mm——
   原点处脚底与平台的穿地拉扯（tests/model_skin_check.py 地面净空断言） */
o.hipY = 0.965 - 0.012 * (0.5 - 0.5 * Math.cos(2 * p));
      return o;
    }
  },
  /* 挥手：右臂举起摆动 + 身体轻微摇晃，2 秒循环 */
  wave: {
    name: 'Wave', duration: 2.0, fps: 12,
    pose: function (t) {
      var slow = 2 * Math.PI * t / 2.0;
      var s = Math.sin(slow);
      var fast = 2 * Math.PI * t / 0.6667;
      var o = {};
      o.hips = qz(0.012 * s);
      o.spine = qz(0.030 * s);
      o.chest = qz(0.020 * s);
      o.head = qz(0.055 * Math.sin(slow + 0.8));
      o.upperArmR = qz(-2.30 + 0.06 * s);
      o.foreArmR = qz(0.42 * Math.sin(fast));
      o.handR = qz(0.24 * Math.sin(fast + 0.6));
      o.upperArmL = qx(0.08 * s);
      o.foreArmL = qx(-0.30);
      return o;
    }
  }
};
/* 导出顺序：Walk 第一（引擎只取第一个动画），Wave 第二备用 */
var CLIP_ORDER = ['walk', 'wave'];

/* ================= 节点静止局部平移（导出平移通道用） ================= */
function restLocalTranslation(i) {
  var b = BONES[i];
  if (b.parent < 0) return b.pos.slice();
  var pp = BONES[b.parent].pos;
  return [b.pos[0] - pp[0], b.pos[1] - pp[1], b.pos[2] - pp[2]];
}

/* ================= 导出 GLB（glTF 2.0 二进制） ================= */
var LAST_GROUP_COUNT = 0;   // 颜色分组数（= 材质数，main 里打印用）

function buildGLB() {
  var views = [], chunks = [], offset = 0;

  function addView(arr, target) {
    var bytes = new Uint8Array(arr.buffer, arr.byteOffset, arr.byteLength);
    var v = { buffer: 0, byteOffset: offset, byteLength: bytes.byteLength };
    if (target) v.target = target;
    views.push(v);
    chunks.push(bytes);
    offset += bytes.byteLength;
    var pad = (4 - (offset % 4)) % 4;
    if (pad) { chunks.push(new Uint8Array(pad)); offset += pad; }
    return views.length - 1;
  }
  var accessors = [];
  function addAcc(view, compType, count, type, extra) {
    var a = { bufferView: view, componentType: compType, count: count, type: type };
    if (extra) for (var kk in extra) a[kk] = extra[kk];
    accessors.push(a);
    return accessors.length - 1;
  }

  var N = VTX_COUNT;
  var pos = new Float32Array(MESH.pos);
  var nrm = new Float32Array(MESH.nrm);
  var col = new Float32Array(MESH.col);
  var jnt = new Uint8Array(MESH.jnt);
  var wgt = new Float32Array(MESH.wgt);
  var i, j, k;

  var mn = [1e9, 1e9, 1e9], mx = [-1e9, -1e9, -1e9];
  for (i = 0; i < N; i++) {
    for (var d = 0; d < 3; d++) {
      var val = pos[i*3 + d];
      if (val < mn[d]) mn[d] = val;
      if (val > mx[d]) mx[d] = val;
    }
  }

  /* 共享顶点属性（所有 primitive 复用同一批 accessor） */
  var posAcc = addAcc(addView(pos, 34962), 5126, N, 'VEC3', { min: mn, max: mx });
  var nrmAcc = addAcc(addView(nrm, 34962), 5126, N, 'VEC3');
  var colAcc = addAcc(addView(col, 34962), 5126, N, 'VEC3');
  var jntAcc = addAcc(addView(jnt, 34962), 5121, N, 'VEC4');
  var wgtAcc = addAcc(addView(wgt, 34962), 5126, N, 'VEC4');

  /* ---- 按顶点色拆三角形 → 每色一个 primitive + 一个材质 ----
     （引擎不读 COLOR_0，颜色必须走材质 baseColorFactor → diffuse） */
  var groups = [], groupMap = {};
  for (var ti = 0; ti < MESH.idx.length; ti += 3) {
    var a = MESH.idx[ti], b = MESH.idx[ti + 1], c = MESH.idx[ti + 2];
    var key = Math.round(MESH.col[a*3]*255) + '_' + Math.round(MESH.col[a*3+1]*255) + '_' + Math.round(MESH.col[a*3+2]*255);
    if (!groupMap[key]) {
      groupMap[key] = {
        color: [MESH.col[a*3], MESH.col[a*3+1], MESH.col[a*3+2]],
        indices: []
      };
      groups.push(groupMap[key]);
    }
    groupMap[key].indices.push(a, b, c);
  }
  LAST_GROUP_COUNT = groups.length;
  var materials = [];
  var primitives = groups.map(function (g) {
    var ind = new Uint16Array(g.indices);
    var idxAcc = addAcc(addView(ind, 34963), 5123, g.indices.length, 'SCALAR');
    var pbr = PART_PBR[keyOf(g.color)] || { metallic: 0, roughness: 0.75 };
    materials.push({
      name: 'mat_' + materials.length + '_' + keyOf(g.color),
      pbrMetallicRoughness: {
        baseColorFactor: [g.color[0], g.color[1], g.color[2], 1],
        metallicFactor: pbr.metallic,
        roughnessFactor: pbr.roughness
      }
    });
    return {
      attributes: { POSITION: posAcc, NORMAL: nrmAcc, COLOR_0: colAcc, JOINTS_0: jntAcc, WEIGHTS_0: wgtAcc },
      indices: idxAcc,
      material: materials.length - 1
    };
  });
  function keyOf(c) { /* 材质名后缀（诊断用） */
    var names = Object.keys(COL);
    for (var n = 0; n < names.length; n++) {
      var v = COL[names[n]];
      if (Math.abs(v[0]-c[0]) < 1e-6 && Math.abs(v[1]-c[1]) < 1e-6 && Math.abs(v[2]-c[2]) < 1e-6) return names[n];
    }
    return 'custom';
  }

  /* 逆绑定矩阵：静止姿态下每根骨骼的世界矩阵求逆 = 平移(-restPos) */
  var ibm = new Float32Array(NB * 16);
  for (j = 0; j < NB; j++) {
    var T = mTranslate([-BONES[j].pos[0], -BONES[j].pos[1], -BONES[j].pos[2]]);
    for (k = 0; k < 16; k++) ibm[j*16 + k] = T[k];
  }
  var ibmAcc = addAcc(addView(ibm), 5126, NB, 'MAT4');

  /* 骨骼节点树 */
  var nodes = [], children = [];
  for (i = 0; i < NB; i++) { nodes.push({ name: BONES[i].name, translation: [0, 0, 0] }); children.push([]); }
  for (i = 0; i < NB; i++) {
    var b = BONES[i];
    if (b.parent < 0) nodes[i].translation = b.pos.slice();
    else {
      var pp = BONES[b.parent].pos;
      nodes[i].translation = [b.pos[0] - pp[0], b.pos[1] - pp[1], b.pos[2] - pp[2]];
      children[b.parent].push(i);
    }
  }
  for (i = 0; i < NB; i++) if (children[i].length) nodes[i].children = children[i];
  var MESH_NODE = NB;
  nodes.push({ name: 'Character', mesh: 0, skin: 0 });

  /* 动画：每个片段按 fps 采样为关键帧。
     引擎契约：受动画影响的骨骼必须带平移通道（恒值 = rest 局部平移），
     否则 getMat4AtTick 的 T 用单位阵替换 rest 平移 → 骨架塌缩。
     hips 的平移在 walk 里用 hipY（上下起伏）。 */
  var anims = [];
  CLIP_ORDER.forEach(function (key) {
    var clip = CLIPS[key];
    var K = Math.round(clip.duration * clip.fps) + 1;
    var times = new Float32Array(K);
    for (var ki = 0; ki < K; ki++) times[ki] = clip.duration * ki / (K - 1);
    var tAcc = addAcc(addView(times), 5126, K, 'SCALAR', { min: [0], max: [clip.duration] });

    var poses = [], boneSet = {}, hasHipY = false;
    for (var ki = 0; ki < K; ki++) {
      var p = clip.pose(times[ki]);
      poses.push(p);
      if (p.hipY != null) hasHipY = true;
      for (var bn in p) if (bn !== 'hipY') boneSet[bn] = true;
    }
    var channels = [], samplers = [];
    Object.keys(boneSet).forEach(function (bn) {
      /* 旋转通道 */
      var out = new Float32Array(K * 4);
      for (var ki = 0; ki < K; ki++) {
        var q = poses[ki][bn] || [0, 0, 0, 1];
        out[ki*4] = q[0]; out[ki*4+1] = q[1]; out[ki*4+2] = q[2]; out[ki*4+3] = q[3];
      }
      var oAcc = addAcc(addView(out), 5126, K, 'VEC4');
      samplers.push({ input: tAcc, output: oAcc, interpolation: 'LINEAR' });
      channels.push({ sampler: samplers.length - 1, target: { node: BONE[bn], path: 'rotation' } });

      /* 平移通道：hipY（walk 的 hips）或恒值 rest 平移 */
      var outT = new Float32Array(K * 3);
      var nodeIdx = BONE[bn];
      var rest = restLocalTranslation(nodeIdx);
      for (var ki = 0; ki < K; ki++) {
        var t3 = (bn === 'hips' && hasHipY && poses[ki].hipY != null)
            ? [rest[0], poses[ki].hipY, rest[2]]
            : rest;
        outT[ki*3] = t3[0]; outT[ki*3+1] = t3[1]; outT[ki*3+2] = t3[2];
      }
      var oAcc2 = addAcc(addView(outT), 5126, K, 'VEC3');
      samplers.push({ input: tAcc, output: oAcc2, interpolation: 'LINEAR' });
      channels.push({ sampler: samplers.length - 1, target: { node: nodeIdx, path: 'translation' } });
    });
    anims.push({ name: clip.name, channels: channels, samplers: samplers });
  });

  var joints = [];
  for (i = 0; i < NB; i++) joints.push(i);

  var gltf = {
    asset: { version: '2.0', generator: 'tools/character_glb_export.js' },
    scene: 0,
    scenes: [{ name: 'Scene', nodes: [0, MESH_NODE] }],
    nodes: nodes,
    meshes: [{
      name: 'CharacterMesh',
      primitives: primitives
    }],
    materials: materials,
    skins: [{ name: 'Rig', joints: joints, skeleton: 0, inverseBindMatrices: ibmAcc }],
    animations: anims,
    accessors: accessors,
    bufferViews: views,
    buffers: [{ byteLength: offset }]
  };

  /* 拼装 GLB 容器：header(12) + JSON chunk + BIN chunk */
  var enc = new TextEncoder();
  var jsonBytes = enc.encode(JSON.stringify(gltf));
  var jsonPad = (4 - (jsonBytes.length % 4)) % 4;
  var jsonLen = jsonBytes.length + jsonPad;
  var binLen = offset;
  var total = 12 + 8 + jsonLen + 8 + binLen;
  var buf = new ArrayBuffer(total);
  var dv = new DataView(buf);
  var u8 = new Uint8Array(buf);
  dv.setUint32(0, 0x46546C67, true);   /* 'glTF' */
  dv.setUint32(4, 2, true);
  dv.setUint32(8, total, true);
  dv.setUint32(12, jsonLen, true);
  dv.setUint32(16, 0x4E4F534A, true);  /* 'JSON' */
  u8.set(jsonBytes, 20);
  for (i = 0; i < jsonPad; i++) u8[20 + jsonBytes.length + i] = 0x20;
  var o1 = 20 + jsonLen;
  dv.setUint32(o1, binLen, true);
  dv.setUint32(o1 + 4, 0x004E4942, true); /* 'BIN' */
  var cur = o1 + 8;
  chunks.forEach(function (ch) { u8.set(ch, cur); cur += ch.byteLength; });
  return buf;
}

/* ================= 入口 ================= */
(function main() {
  var outPath = process.argv[2] || path.join(__dirname, '..', 'res', 'model', 'character_rigged.glb');
  var buf = buildGLB();
  fs.mkdirSync(path.dirname(outPath), { recursive: true });
  fs.writeFileSync(outPath, Buffer.from(buf));
  var animNames = CLIP_ORDER.map(function (k) { return CLIPS[k].name; }).join(' / ');
  console.log('[character_glb_export] ' + outPath);
  console.log('  ' + VTX_COUNT + ' verts, ' + TRI_COUNT + ' tris, ' + NB + ' bones, ' +
              'anims: ' + animNames + ' (first = default), materials: ' + LAST_GROUP_COUNT);
})();
