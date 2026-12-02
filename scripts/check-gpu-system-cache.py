#!/usr/bin/env python3
"""Exercise the actual shared cache reader with private/writable/symlink fixtures."""
from pathlib import Path
import json
import subprocess
import tempfile

metal=Path(__file__).resolve().parents[2]/'UniXNU/drivers/AdrenoMetal'
with tempfile.TemporaryDirectory(prefix='uke-gpu-cache-') as tmp:
    root=Path(tmp)
    (root/'Cargo.toml').write_text('[package]\nname="uke-gpu-cache-check"\nversion="0.1.0"\nedition="2024"\n[dependencies]\nlibc="0.2"\nsha2="0.10"\n')
    source='''#[allow(dead_code)]
#[path = SOURCE]
mod system_cache;
#[test]
fn shared_reader_checks_owner_modes_links_and_bounds() {
 use std::os::unix::fs::{PermissionsExt,symlink};
 use std::path::Path;
 let root=std::env::temp_dir().join(format!("uke-gpu-cache-reader-{}",std::process::id()));
 std::fs::create_dir(&root).unwrap();
 std::fs::set_permissions(&root,std::fs::Permissions::from_mode(0o755)).unwrap();
 let owner=unsafe{libc::getuid()};
 assert!(system_cache::SystemLayer::open(&root,&[owner+1]).is_err());
 let layer=system_cache::SystemLayer::open(&root,&[owner]).unwrap();
 std::fs::write(root.join("entry"),b"qualified").unwrap();
 std::fs::set_permissions(root.join("entry"),std::fs::Permissions::from_mode(0o644)).unwrap();
 assert_eq!(layer.read(Path::new("entry"),100).unwrap(),b"qualified");
 assert!(layer.read(Path::new("entry"),2).is_none());
 symlink(root.join("entry"),root.join("link")).unwrap();
 assert!(layer.read(Path::new("link"),100).is_none());
 assert!(layer.read(Path::new("../entry"),100).is_none());
 std::fs::set_permissions(root.join("entry"),std::fs::Permissions::from_mode(0o666)).unwrap();
 assert!(layer.read(Path::new("entry"),100).is_none());
 std::fs::set_permissions(&root,std::fs::Permissions::from_mode(0o777)).unwrap();
 assert!(system_cache::SystemLayer::open(&root,&[owner]).is_err());
 std::fs::remove_dir_all(root).unwrap();
}
'''.replace('SOURCE',json.dumps(str(metal/'bridge/NativeMetalSystemCache.rs')))
    (root/'src').mkdir();(root/'src/lib.rs').write_text(source)
    subprocess.run(['cargo','+1.98.0','test','--offline','--manifest-path',str(root/'Cargo.toml')],check=True)
