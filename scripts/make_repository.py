#!/usr/bin/env python3
"""repository.json (the Hub's Marketplace catalog) for this plugin, on stdout.
Usage: make_repository.py <manifest.json> <archive.tar.gz> <download URL of the archive>"""
import hashlib, json, sys

manifest_path, archive, url = sys.argv[1:4]
m = json.load(open(manifest_path, encoding='utf-8'))
sha = hashlib.sha256(open(archive, 'rb').read()).hexdigest()
entry = {k: m[k] for k in ('id', 'name', 'version', 'author', 'description', 'homepage') if k in m}
if 'min_harmony_version' in m:
    entry['min_harmony_version'] = m['min_harmony_version']  # shown before a download
entry['download_url'] = url
entry['sha256'] = sha
entry['device_definition'] = m['device_definition']
json.dump({'repo_name': 'Navidrome Jukebox', 'repo_version': '1.0.0', 'plugins': [entry]},
          sys.stdout, indent=2, ensure_ascii=False)
sys.stdout.write('\n')
