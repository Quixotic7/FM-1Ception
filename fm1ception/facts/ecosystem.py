#!/usr/bin/env python3
"""The firmware ecosystem page: every listed FM-1 firmware as a point, joined to the firmware it grew from,
laid out so time runs upward and a family spreads around its root.

  ecosystem.py [--out DIR]

DIR is the page (web/site/fm1ception/fwecosystem in the site repo). Writes ecosystem.json and shots/*.jpg
from the library's screen captures. Firmwares FM-1Ception has read come from FirmwareFacts.json; the rest come
from the Cloud lists, with GitHub's fork parent when a harvest has one (harvest.py).
"""
import argparse
import hashlib
import json
import math
import re
import subprocess
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
from pathlib import Path

HERE = Path(__file__).resolve().parent
FACTS = HERE.parent / "Resources" / "FirmwareFacts.json"
SUPPORT = Path.home() / "Library/Application Support/Xfer Records/FM-1Ception"
WORK = Path.home() / "FirmwareFacts"
SITE = Path("/Users/steveduda/Documents/GitHub/FM1ShrubOS/web/site/fm1ception/fwecosystem")

# a family's colour, matched on its name. The rest take FALLBACK in size order.
NAMED = [
    ("felucca", "#f2a33a"), ("dinghy", "#5ec8ff"), ("sloop", "#c084fc"), ("x0x", "#4ade80"),
    ("melodee", "#fb7185"), ("amb", "#f472b6"), ("skiff", "#38bdf8"), ("choral", "#a3e635"),
    ("fomni", "#fb923c"), ("fomi", "#fb923c"), ("fimba", "#fbbf24"), ("grimm", "#f87171"), ("tonitor", "#2dd4bf"),
    ("coral", "#fb923c"), ("fumi", "#e879f9"), ("clipper", "#94a3b8"), ("perf", "#facc15"),
    ("open", "#a8a29e"), ("shrub", "#86efac"), ("beetle", "#d9f99d"), ("loom", "#67e8f9"),
    ("jiant", "#fda4af"), ("obervave", "#fdba74"), ("ctl", "#93c5fd"), ("dub", "#f9a8d4"),
]
FALLBACK = ["#67e8f9", "#818cf8", "#f9a8d4", "#bef264", "#fdba74", "#5eead4", "#fca5a5", "#c4b5fd", "#fde68a", "#99f6e4",
            "#86efac", "#fcd34d", "#7dd3fc", "#d8b4fe", "#fda4af"]
GOLD = math.pi * (3 - math.sqrt(5))


def repo_key(url):
    s = re.sub(r"^https?://", "", (url or "").strip())
    s = re.sub(r"^(www\.)?github\.com/", "", s).removesuffix(".git")
    parts = [p for p in s.split("?")[0].split("/") if p]
    if len(parts) < 2 or "." in parts[0]:
        return ""
    return (parts[0] + "/" + parts[1]).lower()


def nice_repo_name(repo):
    name = repo.split("/")[-1]
    name = re.sub(r"(?i)[-_]?fm-?1$", "", name).replace("-", " ").replace("_", " ").strip()
    return name[:1].upper() + name[1:] if name else repo


def parse_date(s):
    s = (s or "")[:10]
    try:
        return datetime.strptime(s, "%Y-%m-%d")
    except ValueError:
        return None


def load_catalogs():
    """repo -> display fields, and base-id -> repo, from the three Cloud lists."""
    info = {}
    by_id = {}

    def add(repo, **fields):
        k = repo_key(repo)
        if not k:
            return
        cur = info.setdefault(k, {})
        for key, val in fields.items():
            if val and not cur.get(key):
                cur[key] = val
        if fields.get("id"):
            by_id.setdefault(fields["id"].lower(), k)

    mut = json.loads((SUPPORT / "CloudCatalog.json").read_text())
    for e in mut.get("entries", []):
        if e.get("kind", "firmware") != "firmware":
            continue
        if "fm1" not in (e.get("devices") or []):
            continue
        web = ""
        for link in e.get("links") or []:
            url = link.get("url") or ""
            if url and "github.com" not in url:
                web = url
                break
        home = e.get("homepage") or ""
        if home and "github.com" in home:
            home = ""
        add(e.get("repo"), id=e.get("id"), name=e.get("name"), author=e.get("author"),
            author_url=e.get("authorUrl") or "", about=e.get("description") or "",
            web=web or home, added=e.get("added") or "", base_id=(e.get("base") or "").lower(),
            tags=e.get("tags") or [])
    if (SUPPORT / "CloudCatalog-2.json").exists():
        for e in json.loads((SUPPORT / "CloudCatalog-2.json").read_text()).get("firmwares", []):
            add(e.get("repo"), id=e.get("id"), name=e.get("name"), author=e.get("author"),
                about=e.get("about") or "")
    if (SUPPORT / "CloudCatalog-hub.json").exists():
        for e in json.loads((SUPPORT / "CloudCatalog-hub.json").read_text()).get("firmwares", []):
            add(e.get("repo") or e.get("source"), id=e.get("id"), name=e.get("name"),
                author=e.get("author"), about=e.get("what") or "")
    return info, by_id


def load_meta():
    """repo -> harvest meta, for fork parents of firmwares not yet in the facts."""
    out = {}
    meta = WORK / "meta"
    if not meta.exists():
        return out
    for p in meta.glob("*.json"):
        try:
            m = json.loads(p.read_text())
        except json.JSONDecodeError:
            continue
        k = repo_key(m.get("repo") or "")
        if k and not m.get("error"):
            out[k] = m
    return out


def shots_by_repo():
    """repo -> a late (else early) capture, preferring the newest package."""
    lib_path = SUPPORT / "FirmwareLibrary.json"
    if not lib_path.exists():
        return {}
    lib = json.loads(lib_path.read_text())
    screens = SUPPORT / "Screens"
    best = {}
    for it in lib.get("items") or []:
        listing = it.get("listing") or {}
        repo = repo_key(listing.get("repo") or it.get("url") or "")
        if not repo:
            continue
        digest = it.get("digest") or ""
        late = screens / f"{digest}-late.png"
        early = screens / f"{digest}-early.png"
        src = late if late.exists() else early if early.exists() else None
        if not src:
            continue
        rank = (1 if src == late else 0, it.get("modified") or 0)
        if repo not in best or rank > best[repo][0]:
            best[repo] = (rank, src)
    return {k: v[1] for k, v in best.items()}


def origin_names(facts):
    names = []
    for o in facts.get("origins") or []:
        if o.get("fm1"):
            continue
        if o.get("how") not in ("code", "port", "credited"):
            continue
        if o.get("confidence") == "low":
            continue
        n = (o.get("project") or "").split(" (")[0].strip()
        if n and n not in names:
            names.append(n)
    return names[:8]


def build_nodes(facts, info, by_id, meta):
    nodes = {}
    for repo, f in facts.items():
        nodes[repo] = {"facts": f, "info": info.get(repo, {})}
    for repo, inf in info.items():
        nodes.setdefault(repo, {"facts": None, "info": inf})

    def parent_of(repo, node):
        f = node["facts"]
        if f and f.get("base") and f["base"].get("repo"):
            p = f["base"]["repo"].lower()
            if p in nodes and p != repo:
                return p, f["base"].get("how") or "code", f["base"].get("name") or ""
        inf = node["info"]
        bid = inf.get("base_id") or ""
        if bid and bid != "original":
            p = by_id.get(bid)
            if p and p in nodes and p != repo:
                return p, "listed", ""
        m = meta.get(repo) or {}
        for field in ("source", "parent"):
            p = repo_key(m.get(field) or "")
            if p and p in nodes and p != repo:
                return p, "fork", ""
        return None, "", ""

    parents = {}
    for repo, node in nodes.items():
        parents[repo] = parent_of(repo, node)

    # a cycle (A built on B built on A) loses the edge that closed it
    state = {}

    def walk(repo):
        state[repo] = 1
        p = parents[repo][0]
        if p:
            if state.get(p) == 1:
                parents[repo] = (None, "", "")
            elif state.get(p) != 2:
                walk(p)
        state[repo] = 2

    for repo in list(nodes):
        if state.get(repo) != 2:
            walk(repo)
    return nodes, parents


def families_of(nodes, parents):
    """undirected components. a component's name is its trunk: the root with the most descendants."""
    adj = defaultdict(set)
    for repo, (p, _, _) in parents.items():
        if p:
            adj[repo].add(p)
            adj[p].add(repo)
    seen = set()
    comps = []
    for repo in nodes:
        if repo in seen:
            continue
        stack, comp = [repo], []
        seen.add(repo)
        while stack:
            n = stack.pop()
            comp.append(n)
            for m in adj[n]:
                if m not in seen:
                    seen.add(m)
                    stack.append(m)
        comps.append(comp)

    children = defaultdict(list)
    for repo, (p, _, _) in parents.items():
        if p:
            children[p].append(repo)

    def subtree(repo, acc):
        acc.add(repo)
        for c in children[repo]:
            if c not in acc:
                subtree(c, acc)
        return acc

    families = []
    for comp in comps:
        roots = [r for r in comp if not parents[r][0]]
        if not roots:
            roots = comp[:1]
        trunk = max(roots, key=lambda r: len(subtree(r, set())))
        families.append((trunk, comp, roots))
    families.sort(key=lambda f: -len(f[1]))
    return families, children


def named_color(name):
    low = (name or "").lower()
    for needle, color in NAMED:
        if needle in low:
            return color
    return ""


def color_for(name, rank):
    return named_color(name) or FALLBACK[rank % len(FALLBACK)]


def layout(nodes, parents, families, children, dates):
    """time runs up the Y axis. a family spreads around its trunk, generation by generation."""
    known = [d for d in dates.values() if d]
    lo, hi = min(known), max(known)
    span = max((hi - lo).days, 1)

    def y_of(repo):
        d = dates.get(repo) or lo
        return (d - lo).days / span * 12.0

    def jitter(repo, scale):
        h = hashlib.sha1(repo.encode()).digest()
        return ((h[0] / 255) - 0.5) * scale, ((h[1] / 255) - 0.5) * scale

    pos = {}
    placed = []  # cx, cz, radius
    fam_index = {}

    def lay_tree(repo, a0, a1, depth, cx, cz):
        ang = (a0 + a1) / 2
        rad = depth * 2.6
        jx, jz = jitter(repo, 0.85)
        # date sets the family's height; each generation rises a step, so a fork reads upward
        pos[repo] = (cx + math.cos(ang) * rad + jx, y_of(repo) * 1.15 + depth * 1.35, cz + math.sin(ang) * rad + jz)
        kids = sorted(children[repo], key=lambda r: (dates.get(r) or lo, r))
        if not kids:
            return depth
        sizes = []
        for k in kids:
            seen = set()
            stack = [k]
            while stack:
                n = stack.pop()
                if n in seen:
                    continue
                seen.add(n)
                stack.extend(children[n])
            sizes.append(len(seen))
        total = sum(sizes) or 1
        span_a = a1 - a0
        # a lone child keeps a wedge, so a chain does not collapse to a line
        if len(kids) == 1:
            span_a = min(span_a, 0.9)
            a0 = ang - span_a / 2
        a = a0
        deepest = depth
        for k, size in zip(kids, sizes):
            w = span_a * size / total
            deepest = max(deepest, lay_tree(k, a, a + w, depth + 1, cx, cz))
            a += w
        return deepest

    for rank, (trunk, comp, roots) in enumerate(families):
        linked = [r for r in comp if parents[r][0] or children[r]]
        if len(comp) == 1 or not linked:
            fam_index[trunk] = -1  # originals, placed after the families
            for r in comp:
                fam_index[r] = -1
            continue
        need = 3.4 + _depth(trunk, children) * 2.7
        cx = cz = None
        for attempt in range(500):
            radius = 0 if not placed else 7 + attempt * 0.45
            ang = GOLD * rank + attempt * 0.17
            x, z = math.cos(ang) * radius, math.sin(ang) * radius
            if all(math.hypot(x - px, z - pz) >= need + pr + 1.1 for px, pz, pr in placed):
                cx, cz = x, z
                placed.append((x, z, need))
                break
        if cx is None:
            cx, cz = rank * 4.0, 0
            placed.append((cx, cz, need))
        others = [r for r in roots if r != trunk]
        wedges = 1 + len(others)
        lay_tree(trunk, -math.pi, math.pi, 0, cx, cz)
        for i, r in enumerate(others):
            a0 = -math.pi + (i + 1) * (2 * math.pi / wedges)
            lay_tree(r, a0, a0 + 2 * math.pi / wedges, 0, cx, cz)
        for r in comp:
            fam_index[r] = rank
    # originals: a spiral outside everything, still at their own year
    outer = max((math.hypot(x, z) + rad for x, z, rad in placed), default=8) + 3.5
    originals = [r for r, idx in fam_index.items() if idx < 0]
    originals.sort(key=lambda r: (dates.get(r) or lo, r))
    for i, repo in enumerate(originals):
        t = i / max(len(originals) - 1, 1)
        ang = t * math.pi * 6
        jx, jz = jitter(repo, 1.4)
        rad = outer + (i % 5) * 0.7
        pos[repo] = (math.cos(ang) * rad + jx, y_of(repo), math.sin(ang) * rad + jz)
    return pos, fam_index, lo, hi


def _depth(repo, children, seen=None):
    seen = seen or set()
    if repo in seen:
        return 0
    seen.add(repo)
    return 1 + max((_depth(c, children, seen) for c in children[repo]), default=0)


def make_shot(src, dest):
    if dest.exists() and dest.stat().st_size > 0 and dest.stat().st_mtime >= src.stat().st_mtime:
        return True
    dest.parent.mkdir(parents=True, exist_ok=True)
    r = subprocess.run(["sips", "-s", "format", "jpeg", "-s", "formatOptions", "62",
                        "--resampleWidth", "240", str(src), "--out", str(dest)],
                       capture_output=True, text=True)
    return r.returncode == 0 and dest.exists()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=str(SITE))
    ap.add_argument("--facts", default=str(FACTS))
    ap.add_argument("--no-shots", action="store_true")
    a = ap.parse_args()
    out = Path(a.out)
    facts_db = json.loads(Path(a.facts).read_text())
    facts = {k.lower(): v for k, v in facts_db["firmwares"].items()}
    info, by_id = load_catalogs()
    meta = load_meta()
    shots = {} if a.no_shots else shots_by_repo()
    nodes, parents = build_nodes(facts, info, by_id, meta)
    families, children = families_of(nodes, parents)

    dates = {}
    for repo, node in nodes.items():
        f = node["facts"] or {}
        m = meta.get(repo) or {}
        dates[repo] = parse_date(f.get("created")) or parse_date(m.get("created")) or parse_date(node["info"].get("added"))

    pos, fam_index, lo, hi = layout(nodes, parents, families, children, dates)

    # family records, originals last
    fam_repos = defaultdict(list)
    for repo, idx in fam_index.items():
        fam_repos[idx].append(repo)
    fam_out = []
    rank_color = 0
    index_of = {}
    for idx in sorted(k for k in fam_repos if k >= 0):
        trunk = families[idx][0]
        name = (nodes[trunk]["info"].get("name") or nice_repo_name(trunk))
        fam_out.append({"id": idx, "name": name, "color": color_for(name, rank_color), "n": len(fam_repos[idx]),
                        "root": trunk})
        rank_color += 1
    if fam_repos.get(-1):
        fam_out.append({"id": -1, "name": "On their own", "color": "#d6d3ca", "n": len(fam_repos[-1]), "root": ""})

    shot_jobs = []
    node_out = []
    order = sorted(nodes, key=lambda r: ((dates[r] or datetime.max), r))
    for i, repo in enumerate(order):
        index_of[repo] = i
    for repo in order:
        node = nodes[repo]
        f = node["facts"] or {}
        inf = node["info"]
        m = meta.get(repo) or {}
        name = inf.get("name") or nice_repo_name(repo)
        summary = (f.get("summary") or "").strip()
        about = (inf.get("about") or m.get("description") or "").strip()
        if about == summary:
            about = ""
        links = [{"label": "Source", "url": f"https://github.com/{repo}"}]
        web = inf.get("web") or ""
        home = m.get("homepage") or ""
        if home and "github.com" not in home and home != web:
            web = web or home
        if web:
            links.append({"label": "Web", "url": web})
        p, how, _ = parents[repo]
        engines = [e.get("name") for e in (f.get("engines") or []) if e.get("name")][:6]
        shot_name = ""
        src = shots.get(repo)
        if src:
            shot_name = "shots/" + repo.replace("/", "__") + ".jpg"
            shot_jobs.append((src, out / shot_name))
        d = dates[repo]
        x, y, z = pos[repo]
        # the nearest ancestor that is itself a known platform, so a fork stays its own colour inside a family
        color = ""
        walk, seen = repo, set()
        while walk and walk not in seen:
            seen.add(walk)
            wname = nodes[walk]["info"].get("name") or nice_repo_name(walk)
            if named_color(wname) and (walk == repo or len(children[walk]) >= 3 or not parents[walk][0]):
                color = named_color(wname)
                break
            walk = parents[walk][0]
        node_out.append({
            "repo": repo, "name": name, "author": inf.get("author") or repo.split("/")[0],
            "color": color,
            "authorUrl": inf.get("author_url") or "",
            "created": d.strftime("%Y-%m-%d") if d else "",
            "summary": summary, "about": about,
            "family": fam_index[repo], "parent": index_of[p] if p else -1, "how": how,
            "origins": origin_names(f), "engines": engines, "links": links,
            "shot": shot_name, "pos": [round(x, 3), round(y, 3), round(z, 3)],
            "reviewed": bool(f.get("reviewed")), "read": bool(f),
        })
    # family root indexes, now that order is known
    for fam in fam_out:
        if fam["root"]:
            fam["root"] = index_of.get(fam["root"], -1)

    if shot_jobs and not a.no_shots:
        with ThreadPoolExecutor(8) as ex:
            ok = sum(ex.map(lambda j: make_shot(*j), shot_jobs))
        print(f"shots: {ok}/{len(shot_jobs)}")

    doc = {
        "generated": datetime.now().strftime("%Y-%m-%d"),
        "scanned": facts_db.get("scanned") or "",
        "span": [lo.strftime("%Y-%m-%d"), hi.strftime("%Y-%m-%d")],
        "families": fam_out,
        "nodes": node_out,
    }
    out.mkdir(parents=True, exist_ok=True)
    dest = out / "ecosystem.json"
    dest.write_text(json.dumps(doc, ensure_ascii=False, separators=(",", ":")))
    linked = sum(1 for n in node_out if n["parent"] >= 0)
    read = sum(1 for n in node_out if n["read"])
    print(f"{len(node_out)} firmwares, {linked} joined, {read} read, {len(fam_out)} families -> {dest} ({dest.stat().st_size // 1024} KB)")


if __name__ == "__main__":
    main()
