#!/usr/bin/env python3
"""由 docs/third_party/inventory.json 產生 CycloneDX 1.6 JSON SBOM。

不掃二進位、不連網、只用標準函式庫。輸出是確定性的：同一份 inventory 一定產生逐位元組相同的結果
（serialNumber 是 inventory 內容雜湊的 UUIDv5，時間戳取 inventory 的 as_of，元件依 id 排序）。

用法：
  python3 tools/third_party/sbom.py                       # 輸出到 stdout
  python3 tools/third_party/sbom.py -o sbom.cdx.json
  python3 tools/third_party/sbom.py --runs-on client-win  # 只含在某個目標上執行的元件（可重複）
"""
import argparse
import hashlib
import json
import os
import re
import sys
import uuid

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'))
DEFAULT_INVENTORY = os.path.join(ROOT, 'docs', 'third_party', 'inventory.json')
NS = uuid.UUID('6f0b7a52-2f4c-5b1e-9a2d-0c6c1a3e9b10')  # 固定的命名空間，只用來讓 serialNumber 可重現

SPDX_TOKEN = re.compile(r'^[A-Za-z0-9][A-Za-z0-9.+\-]*$')


def license_entry(text):
    """純 SPDX 表示式（例如 MIT、Apache-2.0 OR MIT）就用 expression，其他描述性文字放 name。"""
    if not text:
        return []
    toks = text.replace('(', ' ( ').replace(')', ' ) ').split()
    ok = toks and all(t in ('AND', 'OR', 'WITH', '(', ')') or SPDX_TOKEN.match(t) for t in toks)
    if ok:
        return [{'expression': text}]
    return [{'license': {'name': text}}]


def component_type(c):
    if c['kind'] in ('build-tool',):
        return 'application'
    if c['id'] in ('yt-dlp',):
        return 'application'
    if c['id'].startswith('headset-kde-runtime'):
        return 'platform'
    return 'library'


def to_component(c):
    comp = {
        'type': component_type(c),
        'bom-ref': c['id'],
        'name': c['name'],
    }
    if c.get('version'):
        comp['version'] = c['version']
    if c.get('purl'):
        comp['purl'] = c['purl']
    lic = license_entry(c.get('license'))
    if lic:
        comp['licenses'] = lic
    refs = []
    up = c.get('upstream') or {}
    if up.get('url'):
        refs.append({'type': 'vcs' if 'github.com' in up['url'] or 'gitlab' in up['url'] or 'videolan' in up['url'] else 'website',
                     'url': up['url']})
    if up.get('fork'):
        refs.append({'type': 'vcs', 'url': up['fork'], 'comment': 'fork used by this project'})
    if refs:
        comp['externalReferences'] = refs
    props = [
        ('viplestream:kind', c.get('kind')),
        ('viplestream:tier', str(c.get('tier'))),
        ('viplestream:tier_reason', c.get('tier_reason')),
        ('viplestream:runs_on', ','.join(c.get('runs_on') or [])),
        ('viplestream:provenance', c.get('provenance')),
        ('viplestream:base_commit', c.get('base_commit')),
        ('viplestream:fork_commit', c.get('fork_commit')),
        ('viplestream:paths', ';'.join(c.get('paths') or [])),
        ('viplestream:match', (c.get('match') or {}).get('status')),
    ]
    comp['properties'] = [{'name': k, 'value': v} for k, v in props if v]
    delta = c.get('delta') or {}
    if c.get('base_commit') and (delta.get('patch') or delta.get('summary')):
        ped = {'ancestors': [{'type': 'library', 'name': c['name'] + ' (upstream)', 'version': c['base_commit'],
                              'externalReferences': [{'type': 'vcs', 'url': up['url']}] if up.get('url') else []}]}
        if delta.get('patch'):
            ped['patches'] = [{'type': 'unofficial', 'diff': {'url': delta['patch']}}]
        if delta.get('summary'):
            ped['notes'] = delta['summary']
        comp['pedigree'] = ped
    return comp


def build(inv_bytes, inv, runs_on):
    comps = inv.get('components', [])
    if runs_on:
        comps = [c for c in comps if set(c.get('runs_on') or []) & set(runs_on)]
    comps = sorted(comps, key=lambda c: c['id'])
    digest = hashlib.sha256(inv_bytes + ('|' + ','.join(sorted(runs_on))).encode()).hexdigest()
    bom = {
        'bomFormat': 'CycloneDX',
        'specVersion': '1.6',
        'serialNumber': 'urn:uuid:' + str(uuid.uuid5(NS, digest)),
        'version': 1,
        'metadata': {
            'timestamp': '%sT00:00:00Z' % inv.get('as_of', '1970-01-01'),
            'component': {'type': 'application', 'bom-ref': 'viplestream', 'name': 'VipleStream'},
            'properties': [{'name': 'viplestream:inventory_sha256', 'value': hashlib.sha256(inv_bytes).hexdigest()}]
                          + ([{'name': 'viplestream:runs_on_filter', 'value': ','.join(sorted(runs_on))}] if runs_on else []),
        },
        'components': [to_component(c) for c in comps],
        'dependencies': [{'ref': 'viplestream', 'dependsOn': [c['id'] for c in comps]}],
    }
    return bom


def main():
    ap = argparse.ArgumentParser(description='Generate a CycloneDX SBOM from docs/third_party/inventory.json')
    ap.add_argument('--inventory', default=DEFAULT_INVENTORY)
    ap.add_argument('-o', '--output')
    ap.add_argument('--runs-on', action='append', default=[], help='only components that run on this target (repeatable)')
    args = ap.parse_args()
    with open(args.inventory, 'rb') as f:
        raw = f.read()
    inv = json.loads(raw.decode('utf-8'))
    bom = build(raw, inv, args.runs_on)
    text = json.dumps(bom, ensure_ascii=False, indent=2, sort_keys=False) + '\n'
    if args.output:
        with open(args.output, 'w', encoding='utf-8', newline='\n') as f:
            f.write(text)
    else:
        sys.stdout.reconfigure(encoding='utf-8')
        sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    sys.exit(main())
