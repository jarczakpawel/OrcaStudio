import hashlib
import json
from pathlib import Path

root = Path(__file__).resolve().parents[1] / 'resources/bmcu-ext/macros'
manifest_path = root / 'manifest.json'
manifest = json.loads(manifest_path.read_text(encoding='utf-8'))
previous = {entry['file']: entry for entry in manifest['models']}
models = []
seen_ids = set()
for file in sorted(root.glob('*.json')):
    if file.name == 'manifest.json':
        continue
    profile = json.loads(file.read_text(encoding='utf-8'))
    model_id = profile.get('model_id')
    if (profile.get('schema') != 1 or not isinstance(model_id, str) or not model_id or
            not isinstance(profile.get('revision'), int) or profile['revision'] < 1 or
            not isinstance(profile.get('load'), list) or not profile['load'] or
            not isinstance(profile.get('unload'), list) or not profile['unload'] or
            not all(isinstance(line, str) for line in profile['load'] + profile['unload']) or
            model_id in seen_ids):
        raise ValueError(f'Invalid BMCU macro profile: {file.name}')
    seen_ids.add(model_id)
    old = previous.get(file.name, {})
    models.append({
        'model_id': model_id,
        'model': profile.get('model', old.get('model', file.stem.replace('-', ' '))),
        'file': file.name,
        'revision': profile['revision'],
        'status': profile.get('status', old.get('status', 'prepared')),
        'sha256': hashlib.sha256(file.read_bytes()).hexdigest()
    })
models.sort(key=lambda model: (list(previous).index(model['file']) if model['file'] in previous else len(previous), model['file']))
manifest_path.write_text(json.dumps({'schema': 1, 'models': models}, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
