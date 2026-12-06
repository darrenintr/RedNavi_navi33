import datetime,hashlib,json,os,plistlib,re,shutil,subprocess,sys
from pathlib import Path
ROOT=Path(os.environ.get('RN_ROOT', Path(__file__).resolve().parents[2]))
OC=Path(os.environ.get('RN_OC_DIR', '/Volumes/EFI/OC'))
EFI_VOLUME=os.environ.get('RN_EFI_VOLUME', str(OC.parents[1]))
GUID='7C436110-AB2A-4BBB-A880-FE41995C9F82'
UUID=os.environ.get('RN_EFI_DISK_UUID', '')
def sha(p):return hashlib.sha256(p.read_bytes()).hexdigest()
def call(*args):return subprocess.check_output(args,text=True,stderr=subprocess.PIPE)
def capture(label):
 raw=call('/usr/sbin/ioreg','-rn','RedNaviProbe','-l','-x')
 t={}
 for line in raw.splitlines():
  m=re.search(r'"((?:navi33-|vram-)[^"]+)"\s*=\s*\{([^\n]*)\}',line)
  if m:t[m[1]]={k:int(v,16) for k,v in re.findall(r'"([^"]+)"\s*=\s*(0x[0-9a-fA-F]+)',m[2])}
 loaded=call('/usr/bin/kmutil','showloaded','--list-only')
 image=ROOT/'build/Release/RedNaviNavi33P4.kext/Contents/MacOS/RedNaviNavi33P4'
 uid=call('/usr/bin/dwarfdump','--uuid',str(image)).split()[1]
 modules=[x.strip() for x in loaded.splitlines() if 'org.rednavi' in x]
 report={'observed_at':datetime.datetime.now(datetime.timezone(datetime.timedelta(hours=8))).isoformat(),'label':label,'validation':'Read actual kernel boot telemetry only; no GPU command issued during collection.','boot_time':call('/usr/sbin/sysctl','-n','kern.boottime').strip(),'boot_args':call('/usr/sbin/sysctl','-n','kern.bootargs').strip(),'loaded_rednavi':modules,'build_uuid':uid,'build_sha256':sha(image),'loaded_matches_build':any(uid in x for x in modules),'telemetry':t}
 out=ROOT/'docs/logs/navi33'/('native-init-'+label+'.json')
 with out.open('x') as f:json.dump(report,f,indent=2);f.write('\n')
 print('SAVED',out)
 for n in ['navi33-native-smu-version','navi33-p7-tmr-runtime','navi33-p7-gc-mec-runtime','navi33-p7-gc-rlc-g-runtime','navi33-p7-mes-kiq-data-runtime','navi33-p7-rlc-autoload-runtime','navi33-native-compute','navi33-native-doorbell','navi33-native-mes','navi33-gfx-queue-progress','navi33-gfx-queue']:
  if n in t:print(n,json.dumps(t[n]))
 return report
def deploy(mode,label,extras=()):
 assert UUID,'set RN_EFI_DISK_UUID to the target removable EFI disk UUID'
 info=plistlib.loads(subprocess.check_output(['/usr/sbin/diskutil','info','-plist',EFI_VOLUME]))
 assert info.get('Internal') is False and info.get('DiskUUID')==UUID,'wrong USB identity'
 source=ROOT/'build/Release/RedNaviNavi33P4.kext';target=OC/'Kexts/RedNaviNavi33P4.kext'
 subprocess.run(['/usr/bin/codesign','--verify','--strict',str(source)],check=True)
 backup=OC/('native-init-recovery-'+label);backup.mkdir()
 shutil.copy2(OC/'config.plist',backup/'config.plist');shutil.copytree(target,backup/target.name)
 workspace=ROOT/'build'/('native-init-'+label);workspace.mkdir()
 shutil.copytree(backup,workspace/'previous')
 config=plistlib.load((OC/'config.plist').open('rb'))
 args=[a for a in config['NVRAM']['Add'][GUID]['boot-args'].split() if not a.startswith('rnsmu=')]
 for extra in extras:
  name=extra.split('=',1)[0]
  args=[a for a in args if a.split('=',1)[0]!=name]
  args.append(extra)
 args.append('rnsmu='+str(mode));config['NVRAM']['Add'][GUID]['boot-args']=' '.join(args)
 assert 'boot-args' in config['NVRAM']['Delete'][GUID]
 with (workspace/'config.plist').open('wb') as f:plistlib.dump(config,f,sort_keys=False)
 new=OC/'Kexts/RedNaviNavi33P4.native-new.kext';shutil.copytree(source,new)
 subprocess.run(['/usr/bin/codesign','--verify','--strict',str(new)],check=True)
 assert sha(new/'Contents/MacOS/RedNaviNavi33P4')==sha(source/'Contents/MacOS/RedNaviNavi33P4')
 newconfig=OC/'config.native-new.plist';shutil.copy2(workspace/'config.plist',newconfig)
 subprocess.run(['/usr/bin/plutil','-lint',str(newconfig)],check=True)
 os.rename(target,backup/'previous-installed.kext');os.rename(new,target);os.replace(newconfig,OC/'config.plist')
 state={'phase':'deployed-awaiting-reboot','label':label,'mode':mode,'backup':str(backup),'version':plistlib.load((source/'Contents/Info.plist').open('rb'))['CFBundleVersion'],'boot_args':args,'extras':list(extras),'preboot_time':call('/usr/sbin/sysctl','-n','kern.boottime').strip()}
 (ROOT/'build/native-init-progress.json').write_text(json.dumps(state,indent=2)+'\n')
 print(json.dumps(state,indent=2))
if sys.argv[1]=='deploy':deploy(int(sys.argv[2]),sys.argv[3],sys.argv[4:])
elif sys.argv[1]=='capture':capture(sys.argv[2])
else:raise SystemExit('deploy MODE LABEL or capture LABEL')
