#!/usr/bin/env python3
"""Extract the pinned signed devauth TA from the owner's stock modem image."""
from pathlib import Path
import argparse,json,runpy,subprocess,tempfile,shutil
root=Path(__file__).resolve().parents[1]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('modem',type=Path);args=p.parse_args()
manifest=json.loads((root/'package/KeyboardAuthFirmware.json').read_text())
destination=root/'.cache/firmware/devauth';destination.parent.mkdir(parents=True,exist_ok=True)
with tempfile.TemporaryDirectory(prefix='.devauth-stage-',dir=destination.parent) as tmp:
 stage=Path(tmp)
 for name in manifest['files']:
  subprocess.run(['mcopy','-i',str(args.modem),'::/image/'+name,str(stage/name)],check=True)
 runpy.run_path(str(root/'scripts/keyboard-auth-assets.py'))['pack'](stage,manifest)
 destination.mkdir(exist_ok=True)
 for name in manifest['files']:shutil.copyfile(stage/name,destination/name)
print(destination)
