#!/usr/bin/env python3
"""Write the Homebrew Channel manifest and single-package repository JSON for one released IPK."""
import argparse
import hashlib
import json
import pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
REPO = 'https://github.com/depius/uxair-webos'
RAW = 'https://raw.githubusercontent.com/depius/uxair-webos/main'
TITLES = {'starfish': 'UxAir (webOS 3-4)', 'ndl': 'UxAir (webOS 5+, Beta)'}


def build(media, ipk, asset):
    app = json.loads((ROOT / 'packaging/appinfo.json').read_text())
    data = ipk.read_bytes()
    manifest = {
        'id': app['id'],
        'version': app['version'],
        'type': app['type'],
        'title': app['title'],
        'appDescription': app['appDescription'],
        'iconUri': f'{RAW}/assets/uxair-icon-256.png',
        'sourceUrl': REPO,
        'rootRequired': False,
        'ipkUrl': f'{REPO}/releases/download/v{app["version"]}/{asset}',
        'ipkHash': {'sha256': hashlib.sha256(data).hexdigest()},
        'ipkSize': len(data),
    }
    # The manifest is inlined because github.com release downloads send no CORS header; raw.githubusercontent.com does.
    repo = {'packages': [{
        'id': app['id'],
        'title': TITLES[media],
        'iconUri': manifest['iconUri'],
        'manifestUrl': f'{REPO}/releases/latest/download/uxair-{media}.manifest.json',
        'manifest': manifest,
        'category': 'multimedia',
        'pool': 'main',
        'shortDescription': 'AirPlay receiver for webOS',
    }]}
    return manifest, repo


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--media', required=True, choices=sorted(TITLES))
    parser.add_argument('--ipk', required=True, type=pathlib.Path)
    parser.add_argument('--asset', required=True, help='published release asset name of the IPK')
    parser.add_argument('--out-dir', required=True, type=pathlib.Path)
    args = parser.parse_args()
    manifest, repo = build(args.media, args.ipk, args.asset)
    args.out_dir.mkdir(parents=True, exist_ok=True)
    (args.out_dir / f'uxair-{args.media}.manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    (args.out_dir / f'homebrew-{args.media}.json').write_text(json.dumps(repo, indent=2) + '\n')


if __name__ == '__main__':
    main()
