
# Pre-flight: will AutoRemesher's quad budget hold on this mesh?
#   Q = sqrt(area / N)                       the edge length the tool works at
#   t = thickness of the opposite wall        (ray cast along -normal, opposing faces only)
#   verdict by t/Q:  >=0.5 ok | 0.35..0.5 drift | <0.35 fail (the cover can diverge)
import bpy, bmesh, json, math, os, sys
from mathutils import Vector
from mathutils.bvhtree import BVHTree

ARGS = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
_nums = [a for a in ARGS if a and all(ch.isdigit() or ch == "," for ch in a)]
TARGETS = [int(x) for x in _nums[0].split(",")] if _nums else [20000]
FILES = [a for a in ARGS if a.lower().endswith((".obj", ".fbx"))]

def pct(a, p):
    if not a: return None
    i = min(len(a)-1, max(0, int(round((len(a)-1)*p/100.0))))
    return a[i]

def analyse(path):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    if path.lower().endswith(".fbx"):
        bpy.ops.import_scene.fbx(filepath=path)
    else:
        bpy.ops.wm.obj_import(filepath=path)
    ob = [o for o in bpy.context.scene.objects if o.type == 'MESH'][0]
    me = ob.data
    mw = ob.matrix_world
    verts = [mw @ v.co for v in me.vertices]
    faces = [tuple(p.vertices) for p in me.polygons]
    area = sum(p.area for p in me.polygons)
    # signed volume (closed meshes only)
    vol = 0.0
    for f in faces:
        for i in range(1, len(f)-1):
            a, b, c = verts[f[0]], verts[f[i]], verts[f[i+1]]
            vol += a.dot(b.cross(c)) / 6.0
    vol = abs(vol)
    bm = bmesh.new(); bm.from_mesh(me); bm.normal_update()
    ns = [ (mw.to_3x3() @ v.normal).normalized() for v in bm.verts ]
    bm.free()
    tree = BVHTree.FromPolygons([tuple(v) for v in verts], [list(f) for f in faces],
                                all_triangles=False, epsilon=0.0)
    step = max(1, len(verts)//20000)
    ds = []; accepted = 0; sampled = 0
    for i in range(0, len(verts), step):
        n = ns[i]
        if n.length < 1e-9: continue
        sampled += 1
        o = verts[i] - n * 1e-7
        hit = tree.ray_cast(o, -n, 2.0)
        if hit and hit[0] is not None:
            d = (hit[0] - o).length
            hn = hit[1]
            if d > 1e-6 and hn is not None and hn.normalized().dot(n) < -0.5:
                ds.append(d); accepted += 1
    ds.sort()
    mn = Vector((min(v.x for v in verts), min(v.y for v in verts), min(v.z for v in verts)))
    mx = Vector((max(v.x for v in verts), max(v.y for v in verts), max(v.z for v in verts)))
    rec = {"file": os.path.basename(path), "faces": len(faces), "area_m2": round(area,8),
           "volume_m3": round(vol,10), "bbox_diag_m": round((mx-mn).length,6),
           "samples": sampled, "opposite_wall_samples_pct": round(100.0*accepted/max(1,sampled),2),
           "thickness_mm": {k: (round(pct(ds,p)*1000,4) if pct(ds,p) is not None else None)
                            for k, p in (("p10",10),("p25",25),("p50",50),("p75",75))}}
    # closed-shell thickness from volume / half the area (a thin shell encloses V ~= A_outer * t)
    rec["thickness_from_volume_mm"] = round(1000.0 * vol / (area*0.5), 4) if area > 0 else None
    rec["budget"] = []
    for N in TARGETS:
        Q = math.sqrt(area / N)
        cands = [v for v in (rec["thickness_mm"]["p25"], rec["thickness_mm"]["p50"], rec["thickness_from_volume_mm"]) if v]
        t_mm = max(cands) if cands else None      # the wall the mesh was designed with
        ratio = (t_mm / (Q*1000.0)) if t_mm else None
        verdict = "unknown" if ratio is None else ("ok" if ratio >= 0.5 else ("drift" if ratio >= 0.35 else "fail"))
        rec["budget"].append({"target_quads": N, "quad_edge_mm": round(Q*1000,3),
                              "wall_mm": round(t_mm,3) if t_mm else None,
                              "t_over_Q": round(ratio,3) if ratio else None, "verdict": verdict,
                              "min_budget": int(math.ceil(area/(4.0*(t_mm/1000.0)**2))) if t_mm else None})
    return rec

out = {"targets": TARGETS, "files": []}
for p in FILES:
    r = analyse(p); out["files"].append(r)
    print("[preflight]", r["file"], json.dumps(r["budget"]), "vol_mm", r["thickness_from_volume_mm"])
os.makedirs(r"E:\AI\autoremesher\diag_fbx", exist_ok=True)
with open(r"E:\AI\autoremesher\diag_fbx\preflight.json", "w", encoding="utf-8") as f:
    json.dump(out, f, indent=1)
print("[done]")
