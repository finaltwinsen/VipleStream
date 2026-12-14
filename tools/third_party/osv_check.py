#!/usr/bin/env python3
"""每週第三方弱點檢查：依 docs/third_party/inventory.json 查詢 OSV（https://osv.dev）。

送出去的只有：公開的套件名稱與版本、上游 repo 網址、上游 commit SHA、OSV 弱點 ID。
不送路徑、主機名稱、帳號或任何 inventory 內的其他欄位。只用 Python 標準函式庫。

用法：
  python3 tools/third_party/osv_check.py                         # 查詢並列出結果
  python3 tools/third_party/osv_check.py --summary-md FILE       # 另外把 Markdown 摘要附加到 FILE（CI 用 $GITHUB_STEP_SUMMARY）
  python3 tools/third_party/osv_check.py --json FILE             # 完整結果寫成 JSON
  python3 tools/third_party/osv_check.py --update-baseline       # 把目前所有 HIGH/CRITICAL 記進基準檔

結束碼：
  0  沒有「不在基準檔裡」的 HIGH/CRITICAL
  1  有新的 HIGH/CRITICAL
  2  查詢失敗（網路、API 錯誤、inventory 讀不到）

「新的」＝ (元件 id, 弱點 ID) 不在 docs/third_party/osv_baseline.json 的 acknowledged 清單。
基準檔只代表「已知、已記錄」，不代表風險已接受。
"""
import argparse
import concurrent.futures
import json
import math
import os
import sys
import time
import urllib.error
import urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
DEFAULT_INVENTORY = os.path.join(ROOT, 'docs', 'third_party', 'inventory.json')
DEFAULT_BASELINE = os.path.join(ROOT, 'docs', 'third_party', 'osv_baseline.json')
API = 'https://api.osv.dev/v1'
UA = 'osv-check/1.0 (python-urllib)'
BATCH = 500
SEV_ORDER = ['UNKNOWN', 'NONE', 'LOW', 'MEDIUM', 'HIGH', 'CRITICAL']


# ───────────────────────── HTTP ─────────────────────────
def _request(url, body=None, tries=4):
    data = json.dumps(body).encode() if body is not None else None
    headers = {'User-Agent': UA, 'Accept': 'application/json'}
    if data is not None:
        headers['Content-Type'] = 'application/json'
    last = None
    for i in range(tries):
        try:
            req = urllib.request.Request(url, data=data, headers=headers, method='POST' if data is not None else 'GET')
            with urllib.request.urlopen(req, timeout=60) as r:
                return json.load(r)
        except urllib.error.HTTPError as e:
            last = e
            if e.code == 404:
                return None
            if e.code < 500 and e.code != 429:
                raise
        except (urllib.error.URLError, TimeoutError, ConnectionError) as e:
            last = e
        time.sleep(2 ** i)
    raise RuntimeError('OSV request failed: %s (%s)' % (url, last))


# ───────────────────────── 查詢組裝（只放公開欄位）─────────────────────────
def build_queries(comp):
    """回傳 [(標籤, OSV 查詢物件)]。只取 inventory 的 osv 區塊，其餘欄位一律不送。"""
    out = []
    osv = comp.get('osv') or {}
    for q in osv.get('queries', []):
        if 'commit' in q:
            out.append(('commit ' + q['commit'][:12], {'commit': q['commit']}))
        elif 'git' in q:
            g = q['git']
            out.append(('git %s@%s' % (g['repo'], g['tag']),
                        {'package': {'ecosystem': 'GIT', 'name': g['repo']}, 'version': g['tag']}))
        elif 'purl' in q:
            out.append(('purl ' + q['purl'], {'package': {'purl': q['purl']}}))
        elif 'ecosystem' in q:
            out.append(('%s %s@%s' % (q['ecosystem'], q['name'], q['version']),
                        {'package': {'ecosystem': q['ecosystem'], 'name': q['name']}, 'version': q['version']}))
    lock = osv.get('lockfile')
    if lock:
        out.extend(npm_lockfile_queries(os.path.join(ROOT, lock)))
    return out


def npm_lockfile_queries(path):
    try:
        with open(path, encoding='utf-8') as f:
            lock = json.load(f)
    except OSError as e:
        # 鎖定檔不入 git；少了它就查不到 npm 相依，不能當成「沒有弱點」放行。
        raise SystemExit('ERROR: npm lockfile missing (%s). Generate it first: '
                         'npm install --package-lock-only --ignore-scripts (in its directory)' % e)
    seen = set()
    out = []
    for key, meta in sorted((lock.get('packages') or {}).items()):
        if not key or 'node_modules/' not in key or not meta.get('version'):
            continue
        name = key.rsplit('node_modules/', 1)[1]
        ver = meta['version']
        if (name, ver) in seen:
            continue
        seen.add((name, ver))
        tag = 'npm %s@%s%s' % (name, ver, ' (dev)' if meta.get('dev') else '')
        out.append((tag, {'package': {'ecosystem': 'npm', 'name': name}, 'version': ver}))
    return out


def run_batch(queries):
    """queries: [OSV 查詢物件]；回傳每個查詢的弱點 ID 清單（處理分頁）。"""
    results = [[] for _ in queries]
    pending = list(range(len(queries)))
    tokens = {}
    while pending:
        nxt = []
        for start in range(0, len(pending), BATCH):
            idx = pending[start:start + BATCH]
            body = {'queries': []}
            for i in idx:
                q = dict(queries[i])
                if i in tokens:
                    q['page_token'] = tokens[i]
                body['queries'].append(q)
            resp = _request(API + '/querybatch', body) or {}
            for i, r in zip(idx, resp.get('results', [])):
                results[i].extend(v['id'] for v in r.get('vulns', []) or [])
                if r.get('next_page_token'):
                    tokens[i] = r['next_page_token']
                    nxt.append(i)
        pending = nxt
    return results


# ───────────────────────── 嚴重度 ─────────────────────────
def _roundup(x):
    i = int(round(x * 100000))
    return i / 100000.0 if i % 10000 == 0 else (math.floor(i / 10000) + 1) / 10.0


def cvss3_score(vector):
    try:
        parts = dict(p.split(':', 1) for p in vector.split('/')[1:])
        av = {'N': 0.85, 'A': 0.62, 'L': 0.55, 'P': 0.2}[parts['AV']]
        ac = {'L': 0.77, 'H': 0.44}[parts['AC']]
        changed = parts['S'] == 'C'
        pr = {'N': 0.85, 'L': 0.68 if changed else 0.62, 'H': 0.5 if changed else 0.27}[parts['PR']]
        ui = {'N': 0.85, 'R': 0.62}[parts['UI']]
        cia = {'H': 0.56, 'L': 0.22, 'N': 0.0}
        c, i, a = cia[parts['C']], cia[parts['I']], cia[parts['A']]
    except (KeyError, ValueError):
        return None
    iss = 1 - (1 - c) * (1 - i) * (1 - a)
    impact = 7.52 * (iss - 0.029) - 3.25 * (iss - 0.02) ** 15 if changed else 6.42 * iss
    expl = 8.22 * av * ac * pr * ui
    if impact <= 0:
        return 0.0
    return _roundup(min(1.08 * (impact + expl), 10)) if changed else _roundup(min(impact + expl, 10))


def cvss4_approx(vector):
    """CVSS v4 沒有簡單公式（官方用 macrovector 查表）。這裡把 v4 指標對應回 v3 再用 v3 公式估分，
    只用來分 HIGH/CRITICAL 等級；輸出會標「approx」。"""
    try:
        p = dict(x.split(':', 1) for x in vector.split('/')[1:])
        rank = {'N': 0, 'L': 1, 'H': 2}
        back = {0: 'N', 1: 'L', 2: 'H'}
        v3 = 'CVSS:3.1/AV:%s/AC:%s/PR:%s/UI:%s/S:U/C:%s/I:%s/A:%s' % (
            p['AV'], 'H' if (p['AC'] == 'H' or p.get('AT') == 'P') else 'L', p['PR'], 'N' if p['UI'] == 'N' else 'R',
            back[max(rank[p['VC']], rank[p.get('SC', 'N')])], back[max(rank[p['VI']], rank[p.get('SI', 'N')])],
            back[max(rank[p['VA']], rank[p.get('SA', 'N')])])
    except (KeyError, ValueError):
        return None
    return cvss3_score(v3)


def score_to_sev(s):
    if s is None:
        return 'UNKNOWN'
    if s == 0:
        return 'NONE'
    if s < 4:
        return 'LOW'
    if s < 7:
        return 'MEDIUM'
    if s < 9:
        return 'HIGH'
    return 'CRITICAL'


WORD = {'critical': 'CRITICAL', 'high': 'HIGH', 'important': 'HIGH', 'moderate': 'MEDIUM', 'medium': 'MEDIUM',
        'low': 'LOW', 'negligible': 'LOW', 'none': 'NONE'}


def severity_of(vuln):
    """回傳 (等級, 來源說明)。取所有可用來源中最高的一個。"""
    cands = []
    ds = (vuln.get('database_specific') or {}).get('severity')
    if isinstance(ds, str) and ds.lower() in WORD:
        cands.append((WORD[ds.lower()], 'database_specific'))
    v4 = []
    for s in vuln.get('severity') or []:
        typ, val = s.get('type', ''), s.get('score', '')
        if typ == 'CVSS_V3':
            sc = cvss3_score(val)
            if sc is not None:
                cands.append((score_to_sev(sc), 'CVSS_V3 %.1f' % sc))
        elif typ == 'CVSS_V4':
            sc = cvss4_approx(val)
            if sc is not None:
                v4.append((score_to_sev(sc), 'CVSS_V4 approx %.1f' % sc))
        elif isinstance(val, str) and val.lower() in WORD:
            cands.append((WORD[val.lower()], typ or 'severity'))
    for aff in vuln.get('affected') or []:
        for blk in (aff.get('ecosystem_specific') or {}, aff.get('database_specific') or {}):
            v = blk.get('severity')
            if isinstance(v, str) and v.lower() in WORD:
                cands.append((WORD[v.lower()], 'affected'))
    if not cands:
        cands = v4  # 只有 v4 向量時才用估算值
    if not cands:
        return ('UNKNOWN', 'no severity')
    return max(cands, key=lambda c: SEV_ORDER.index(c[0]))


def dev_only(v):
    """npm lockfile 裡只出現在開發相依（建置工具）的弱點。"""
    return bool(v['via']) and all(l.endswith('(dev)') for l in v['via'])


def fetch_vulns(ids):
    details = {}

    def one(vid):
        return vid, _request('%s/vulns/%s' % (API, vid))

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
        for vid, v in ex.map(one, sorted(ids)):
            details[vid] = v or {'id': vid}
    return details


# ───────────────────────── 主流程 ─────────────────────────
def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--inventory', default=DEFAULT_INVENTORY)
    ap.add_argument('--baseline', default=DEFAULT_BASELINE)
    ap.add_argument('--update-baseline', action='store_true')
    ap.add_argument('--summary-md')
    ap.add_argument('--json')
    args = ap.parse_args()

    try:
        with open(args.inventory, encoding='utf-8') as f:
            inv = json.load(f)
    except (OSError, ValueError) as e:
        print('ERROR: cannot read inventory: %s' % e, file=sys.stderr)
        return 2

    comps = inv.get('components', [])
    plan = []  # (component, label, query)
    unqueryable = []
    for c in comps:
        qs = build_queries(c)
        if not qs:
            unqueryable.append(c)
        for label, q in qs:
            plan.append((c, label, q))

    try:
        ids_per_query = run_batch([q for _, _, q in plan])
        all_ids = {i for ids in ids_per_query for i in ids}
        details = fetch_vulns(all_ids)
    except Exception as e:  # noqa: BLE001
        print('ERROR: %s' % e, file=sys.stderr)
        return 2

    # 每個元件合併同一個弱點的別名（CVE／GHSA／UBUNTU-CVE 等），只計一次
    findings = {}
    for (c, label, _), ids in zip(plan, ids_per_query):
        f = findings.setdefault(c['id'], {'component': c, 'vulns': {}, 'queries': [], 'alias_seen': set()})
        f['queries'].append(label)
        for vid in ids:
            v = details.get(vid) or {}
            if v.get('withdrawn'):
                continue
            names = {vid} | set(v.get('aliases') or []) | set(v.get('upstream') or [])
            if names & f['alias_seen'] and vid not in f['vulns']:
                # 別名已經記過：保留較高的嚴重度
                for k, e in f['vulns'].items():
                    if names & e['names']:
                        sev = severity_of(v)
                        if SEV_ORDER.index(sev[0]) > SEV_ORDER.index(e['severity']):
                            e['severity'], e['severity_source'] = sev
                        e['names'] |= names
                        e['via'].add(label)
                        break
                continue
            if vid in f['vulns']:
                f['vulns'][vid]['via'].add(label)
                continue
            sev, src = severity_of(v)
            f['vulns'][vid] = {'id': vid, 'severity': sev, 'severity_source': src, 'summary': (v.get('summary') or v.get('details') or '')[:140].replace('\n', ' '),
                               'names': names, 'via': {label}}
            f['alias_seen'] |= names

    baseline = {}
    if os.path.exists(args.baseline):
        with open(args.baseline, encoding='utf-8') as fh:
            baseline = (json.load(fh) or {}).get('acknowledged', {})

    rows = []
    for cid, f in sorted(findings.items(), key=lambda kv: (kv[1]['component'].get('tier', 9), kv[0])):
        for v in sorted(f['vulns'].values(), key=lambda e: (-SEV_ORDER.index(e['severity']), e['id'])):
            known = baseline.get(cid, [])
            is_new = v['severity'] in ('HIGH', 'CRITICAL') and not (v['names'] & set(known))
            rows.append((f['component'], v, is_new))

    new_hc = [r for r in rows if r[2]]
    hc = [r for r in rows if r[1]['severity'] in ('HIGH', 'CRITICAL')]
    with_findings = {r[0]['id'] for r in rows}
    queried = [c for c in comps if c not in unqueryable]
    clean = [c for c in queried if c['id'] not in with_findings]

    # ── 文字輸出 ──
    print('OSV check  inventory as_of=%s  components=%d  queried=%d  queries=%d' % (inv.get('as_of'), len(comps), len(queried), len(plan)))
    print('  components with findings: %d   queried, no findings: %d   not queryable (no ecosystem/commit): %d'
          % (len(with_findings), len(clean), len(unqueryable)))
    count = {s: 0 for s in SEV_ORDER}
    for _, v, _ in rows:
        count[v['severity']] += 1
    print('  findings by severity: ' + ', '.join('%s=%d' % (s, count[s]) for s in reversed(SEV_ORDER)))
    print('  HIGH/CRITICAL: %d   new (not in baseline): %d' % (len(hc), len(new_hc)))
    print()
    cur = None
    for comp, v, is_new in rows:
        if comp['id'] != cur:
            cur = comp['id']
            print('[tier %s] %s  (%s)' % (comp.get('tier'), comp['id'], comp.get('version', '')[:70]))
        print('   %-9s %-24s %s%s%s' % (v['severity'], v['id'], 'NEW ' if is_new else '', 'dev-only ' if dev_only(v) else '', v['summary'][:90]))
    if unqueryable:
        print()
        print('not queryable: ' + ', '.join(c['id'] for c in unqueryable))

    # ── 機器可讀輸出 ──
    if args.json:
        out = {'as_of': inv.get('as_of'), 'components_total': len(comps), 'queried': len(queried),
               'not_queryable': [c['id'] for c in unqueryable], 'clean': [c['id'] for c in clean],
               'findings': [{'component': comp['id'], 'tier': comp.get('tier'), 'id': v['id'], 'aliases': sorted(v['names'] - {v['id']}),
                             'severity': v['severity'], 'severity_source': v['severity_source'], 'new': is_new,
                             'via': sorted(v['via']), 'dev_only': dev_only(v), 'summary': v['summary']} for comp, v, is_new in rows]}
        with open(args.json, 'w', encoding='utf-8') as fh:
            json.dump(out, fh, ensure_ascii=False, indent=1)

    if args.summary_md:
        lines = ['## Third-party OSV check', '',
                 '- components: %d, queried: %d, with findings: %d, no findings: %d, not queryable: %d'
                 % (len(comps), len(queried), len(with_findings), len(clean), len(unqueryable)),
                 '- findings by severity: ' + ', '.join('%s=%d' % (s, count[s]) for s in reversed(SEV_ORDER)),
                 '- HIGH/CRITICAL: %d, **new (not in baseline): %d**' % (len(hc), len(new_hc)),
                 '- "no findings" includes upstreams OSV has no data for; it does not mean the component is clean.', '']
        if hc:
            lines += ['| tier | component | severity | id | new | dev-only | summary |', '|---|---|---|---|---|---|---|']
            for comp, v, is_new in rows:
                if v['severity'] in ('HIGH', 'CRITICAL'):
                    lines.append('| %s | %s | %s | %s | %s | %s | %s |' % (comp.get('tier'), comp['id'], v['severity'], v['id'],
                                                                          'yes' if is_new else '', 'yes' if dev_only(v) else '',
                                                                          v['summary'][:80].replace('|', '/')))
        with open(args.summary_md, 'a', encoding='utf-8') as fh:
            fh.write('\n'.join(lines) + '\n')

    if args.update_baseline:
        ack = {}
        for comp, v, _ in rows:
            if v['severity'] in ('HIGH', 'CRITICAL'):
                ack.setdefault(comp['id'], []).append(v['id'])
        with open(args.baseline, 'w', encoding='utf-8', newline='\n') as fh:
            json.dump({'note': 'Known HIGH/CRITICAL OSV findings, recorded so the weekly check only fails on new ones. '
                               'Being listed here does not mean the risk is accepted.',
                       'as_of': inv.get('as_of'), 'acknowledged': {k: sorted(v) for k, v in sorted(ack.items())}},
                      fh, indent=2)
            fh.write('\n')
        print('\nbaseline written: %s (%d entries)' % (os.path.relpath(args.baseline, ROOT), sum(len(v) for v in ack.values())))
        return 0

    return 1 if new_hc else 0


if __name__ == '__main__':
    sys.exit(main())
