#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""蒙皮拉伸回归测试：解析 res/model/character_rigged.glb（真实入库资产），
用其自身骨架/动画/权重做 LBS 蒙皮，量走路各相位下网格边的拉伸比并断言阈值。

背景：踝部混合权重曾造成脚步拉扯（边拉伸峰值 1.82）；修复约定：
  - 踝部无混合（裤管全小腿、鞋全脚）→ 踝部区域拉伸必须恒为 1.0
  - 膝/髋过渡带加宽摊薄梯度 → 峰值受阈值约束
改权重、重新导出模型后必须跑本测试：python3 tests/model_skin_check.py
退出码 0=通过，1=失败（打印每个超标区域）。"""
import json
import math
import struct
import sys
from pathlib import Path

GLB_PATH = Path(__file__).resolve().parent.parent / 'res' / 'model' / 'character_rigged.glb'

# 断言阈值（由实测定：修复后 踝=1.000、膝≈1.21、髋≈1.37、压缩最小≈0.56，留约 10% 余量）
TH_ANKLE = 1.05      # y<0.30（踝/鞋区）任何边任何相位不得超过
TH_LEG = 1.30        # y<0.60（小腿/膝区）
TH_ALL = 1.45        # y<0.96（含髋区）整体上限
TH_ARM = 1.30        # 臂区（|x|>0.19 且 y>0.96，肩肘腕全程）
TH_COMPRESS = 0.50   # 任意边压缩下限（修复前实测 0.42，修复后 0.56）
TH_SOLE_CLEARANCE = 0.002  # 步态循环鞋底最低 y（旧 hipY 0.95-0.03 时实测 -0.029 穿地）

def parse_glb(data):
    assert data[:4] == b'glTF', 'not a GLB'
    js_len = struct.unpack_from('<I', data, 12)[0]
    gltf = json.loads(data[20:20 + js_len])
    bin_len = struct.unpack_from('<I', data, 20 + js_len)[0]      # BIN 块头紧跟 JSON 块
    blob = data[20 + js_len + 8:20 + js_len + 8 + bin_len]
    return gltf, blob

def read_accessor(gltf, blob, idx):
    acc = gltf['accessors'][idx]
    bv = gltf['bufferViews'][acc['bufferView']]
    off = bv.get('byteOffset', 0) + acc.get('byteOffset', 0)
    ncomp = {'SCALAR': 1, 'VEC2': 2, 'VEC3': 3, 'VEC4': 4, 'MAT4': 16}[acc['type']]
    fmt = {5126: ('f', 4), 5121: ('B', 1), 5123: ('H', 2)}[acc['componentType']]
    size = fmt[1] * ncomp
    out = []
    for i in range(acc['count']):
        out.append(struct.unpack_from('<' + fmt[0] * ncomp, blob, off + i * size))
    return out

def quat_slerp(a, b, t):
    dot = a[0]*b[0] + a[1]*b[1] + a[2]*b[2] + a[3]*b[3]
    if dot < 0:
        b = (-b[0], -b[1], -b[2], -b[3]); dot = -dot
    if dot > 0.9995:
        return tuple(a[i] + t * (b[i] - a[i]) for i in range(4))
    th = math.acos(min(1.0, dot))
    s = math.sin(th)
    wa = math.sin((1 - t) * th) / s
    wb = math.sin(t * th) / s
    return tuple(a[i] * wa + b[i] * wb for i in range(4))

# 统一约定：矩阵 = 16 元素行主序扁平列表（m[r*4+c]），列向量变换 p' = M·p，平移在第4列 m[3]/m[7]/m[11]
def m_mul(a, b):
    return [sum(a[i * 4 + k] * b[k * 4 + j] for k in range(4)) for i in range(4) for j in range(4)]

def m_from_tr(t, q):
    x, y, z, w = q
    x2, y2, z2 = x + x, y + y, z + z
    xx, xy, xz = x * x2, x * y2, x * z2
    yy, yz, zz = y * y2, y * z2, z * z2
    wx, wy, wz = w * x2, w * y2, w * z2
    return [1 - (yy + zz), xy - wz, xz + wy, t[0],
            xy + wz, 1 - (xx + zz), yz - wx, t[1],
            xz - wy, yz + wx, 1 - (xx + yy), t[2],
            0, 0, 0, 1]

def m_apply(m, p):
    return (m[0]*p[0] + m[1]*p[1] + m[2]*p[2] + m[3],
            m[4]*p[0] + m[5]*p[1] + m[6]*p[2] + m[7],
            m[8]*p[0] + m[9]*p[1] + m[10]*p[2] + m[11])

def clip_name_is_walk(name):
    return 'walk' in name.lower()

def main():
    gltf, blob = parse_glb(GLB_PATH.read_bytes())
    nodes = gltf['nodes']
    skin = gltf['skins'][0]
    mesh_prim = gltf['meshes'][0]['primitives'][0]
    attrs = mesh_prim['attributes']

    pos = read_accessor(gltf, blob, attrs['POSITION'])
    joints = read_accessor(gltf, blob, attrs['JOINTS_0'])
    weights = read_accessor(gltf, blob, attrs['WEIGHTS_0'])
    # 多 primitive（按顶点色拆分，共享同一批顶点属性）：聚合全部索引
    indices = []
    for prim in gltf['meshes'][0]['primitives']:
        indices.extend(v[0] for v in read_accessor(gltf, blob, prim['indices']))
    ibm_flat = read_accessor(gltf, blob, skin['inverseBindMatrices'])  # 每骨骼16个标量（glTF 列主序存储）
    ibm = []
    for m in ibm_flat:          # 列主序 → 行主序扁平
        ibm.append([m[c * 4 + r] for r in range(4) for c in range(4)])

    # 节点层级
    children = {}
    for i, n in enumerate(nodes):
        for c in n.get('children', []):
            children[c] = i

    def world_chain(node_idx):
        chain = []
        while node_idx is not None:
            chain.append(node_idx)
            node_idx = children.get(node_idx)
        return list(reversed(chain))

    def node_world(node_idx, pose_rot, pose_trans):
        w = None
        for ni in world_chain(node_idx):
            n = nodes[ni]
            t = pose_trans.get(ni, n.get('translation', (0, 0, 0)))
            q = pose_rot.get(ni, n.get('rotation', (0, 0, 0, 1)))
            local = m_from_tr(t, q)
            w = local if w is None else m_mul(w, local)
        return w

    # 取全部动画片段
    clips = []
    for anim in gltf['animations']:
        times = read_accessor(gltf, blob, anim['samplers'][0]['input'])
        dur = times[-1][0]
        rot_ch = {}
        tr_ch = {}
        for ch in anim['channels']:
            tgt = ch['target']
            samp = anim['samplers'][ch['sampler']]
            keys = read_accessor(gltf, blob, samp['input'])
            vals = read_accessor(gltf, blob, samp['output'])
            if tgt['path'] == 'rotation':
                rot_ch[tgt['node']] = (keys, vals)
            elif tgt['path'] == 'translation':
                tr_ch[tgt['node']] = (keys, vals)

        def sample(t, rot_ch=rot_ch, tr_ch=tr_ch, dur=dur):
            def smp(ch):
                keys, vals = ch
                tt = t % (dur + 1e-6)
                for i in range(len(keys) - 1):
                    if keys[i][0] <= tt <= keys[i + 1][0]:
                        f = (tt - keys[i][0]) / max(1e-9, keys[i + 1][0] - keys[i][0])
                        return quat_slerp(vals[i], vals[i + 1], f) if len(vals[i]) == 4 \
                            else tuple(vals[i][k] * (1 - f) + vals[i + 1][k] * f for k in range(3))
                return vals[-1]
            return ({ni: smp(ch) for ni, ch in rot_ch.items()},
                    {ni: smp(ch) for ni, ch in tr_ch.items()})

        clips.append({'name': anim['name'], 'dur': dur, 'sample': sample})

    # 蒙皮矩阵（骨骼节点索引 → 世界*IBM）
    joint_nodes = skin['joints']
    def skin_matrices(pose):
        rot, tr = pose
        return [m_mul(node_world(jn, rot, tr), ibm[ji]) for ji, jn in enumerate(joint_nodes)]

    def skin_all(mats):
        out = []
        for i in range(len(all_pos)):
            px, py, pz = all_pos[i]
            j = joints[i]; w = weights[i]
            x = y = z = 0.0
            for k in range(4):
                if w[k] == 0:
                    continue
                sx, sy, sz = m_apply(mats[j[k]], (px, py, pz))
                x += sx * w[k]; y += sy * w[k]; z += sz * w[k]
            out.append((x, y, z))
        return out

    def vlen(a, b):
        return math.sqrt(sum((a[k] - b[k]) ** 2 for k in range(3)))

    # 自检：静止姿态（无动画）蒙皮必须还原原始顶点 —— 锚定矩阵/存储约定
    all_pos = pos
    rest = skin_all(skin_matrices(({}, {})))
    rest_err = max(vlen(rest[i], pos[i]) for i in range(0, len(pos), 7))
    assert rest_err < 1e-4, f'静止姿态蒙皮还原失败（最大误差 {rest_err:.6f}）——矩阵约定有误'

    # 边集合（去重），预先分类区域：踝/小腿/髋（腿，y≤0.96）与臂（|x|>0.19 且 y>0.96）
    def zone_of(a, b):
        ya, yb = pos[a][1], pos[b][1]
        if max(ya, yb) > 0.96:
            if abs(pos[a][0]) > 0.19 and abs(pos[b][0]) > 0.19:
                return 'arm'
            return None
        ymid = (ya + yb) / 2
        return 'ankle' if ymid < 0.30 else ('leg' if ymid < 0.60 else 'all')

    edges = set()
    for tri in range(0, len(indices), 3):
        for a, b in ((indices[tri], indices[tri+1]), (indices[tri+1], indices[tri+2]),
                     (indices[tri+2], indices[tri])):
            key = (a, b) if a < b else (b, a)
            z = zone_of(*key)
            if z:
                edges.add((key[0], key[1], z))
    fails = []
    n_phases = 8
    report = []
    # 地面净空用顶点集：鞋（静止 y<0.10 的最低一圈，即脚底）
    sole_idx = [i for i in range(len(pos)) if pos[i][1] < 0.02]
    for clip in clips:
        worst = {'ankle': (0, None), 'leg': (0, None), 'all': (0, None),
                 'arm': (0, None)}
        min_compress = 1.0
        sole_min_y = 1e9
        for ph in range(n_phases):
            t = clip['dur'] * ph / n_phases
            sk = skin_all(skin_matrices(clip['sample'](t)))
            for a, b, z in edges:
                rl = vlen(pos[a], pos[b])
                if rl < 1e-6:
                    continue
                r = vlen(sk[a], sk[b]) / rl
                ymid = (pos[a][1] + pos[b][1]) / 2
                if r > worst[z][0]:
                    worst[z] = (r, ymid)
                if r < min_compress:
                    min_compress = r
            if clip_name_is_walk(clip['name']):
                for si in sole_idx:
                    if sk[si][1] < sole_min_y:
                        sole_min_y = sk[si][1]
        clip_name = clip['name']
        zones = (('ankle', f'踝区 y<0.30', TH_ANKLE),
                 ('leg', '小腿/膝 y<0.60', TH_LEG),
                 ('all', '含髋 y<0.96', TH_ALL),
                 ('arm', '臂区 |x|>0.19 y>0.96', TH_ARM))
        for zone, label, th in zones:
            r, ym = worst[zone]
            report.append(f'  [{clip_name:<4}] {label:<22} 最大拉伸 {r:.3f} @y≈{ym:.2f}  '
                          f'阈值 {th:.2f}  [{"OK" if r <= th else "FAIL"}]')
            if r > th:
                fails.append(f'[{clip_name}] {zone} 拉伸 {r:.3f} > {th:.2f} @y≈{ym:.2f}')
        c = min_compress
        report.append(f'  [{clip_name:<4}] 压缩下限                最小 {c:.3f}  '
                      f'阈值 ≥{TH_COMPRESS:.2f}  [{"OK" if c >= TH_COMPRESS else "FAIL"}]')
        if c < TH_COMPRESS:
            fails.append(f'[{clip_name}] 压缩 {c:.3f} < {TH_COMPRESS:.2f}')
        # 地面净空：步态循环里鞋底不得穿透地面（y<0），且保留 ≥2mm 净空
        if clip_name_is_walk(clip_name) and sole_idx:
            ok = sole_min_y >= TH_SOLE_CLEARANCE
            report.append(f'  [{clip_name:<4}] 地面净空(鞋底最低y)      {sole_min_y:+.4f}  '
                          f'阈值 ≥{TH_SOLE_CLEARANCE:+.2f}  [{"OK" if ok else "FAIL"}]')
            if not ok:
                fails.append(f'[{clip_name}] 鞋底穿地：最低 y {sole_min_y:+.4f} < '
                             f'{TH_SOLE_CLEARANCE:+.2f}（hipY 基线/振幅过大）')

    print(f'资产: {GLB_PATH.name}  顶点={len(pos)} 骨骼={len(joint_nodes)} '
          f'片段={[c["name"] for c in clips]}  采样相位={n_phases}')
    print('\n'.join(report))
    if fails:
        print('\n蒙皮拉伸回归: FAIL')
        for f in fails:
            print(f'  - {f}')
        return 1
    print('\n蒙皮拉伸回归: PASS')
    return 0

if __name__ == '__main__':
    sys.exit(main())
