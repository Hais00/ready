# SPDX-License-Identifier: GPL-3.0-only
"""Durable download adapter for Steam and Epic Games. Private metadata, no persisted credentials.

A download_run request owns the supervised process and inherited installation
lease. Control requests write desired state only, never signal a persisted PID.
Pause/cancel stop the owned engine without deleting game/cache/personal files.
"""
import contextlib,fcntl,hashlib,json,os,pathlib,re,selectors,signal,stat,subprocess,tempfile,time,uuid,zlib
from bridge import BridgeError,emit
from state_paths import state_root
from steam_install_plan import normalize as install_plan,normalize_epic,preflight as install_preflight,expected_manifests,volume_uuid_for_fd
from install_lock import private_directory,file_lock,installation_lease,verify_installation,identity
from installation_anticheat import VERSION as ANTICHEAT_SCAN_VERSION, scan_launches

OPERATIONS={'download_prepare','download_run','download_status','download_list','download_control','download_resolve_launch'}
PREFIX=b'READY_DOWNLOAD_V1 '
NETWORK_ERRORS={'network_error','network_timeout'}
ENGINE_ERRORS=NETWORK_ERRORS|{'authentication_required','not_authorized','disk_full','local_io','integrity_error','engine_cancelled','rate_limited'}
ACTIVE={'preparing','downloading','verifying','pausing','cancelling'}

def uid(value):
    try:return str(uuid.UUID(value))
    except (ValueError,TypeError,AttributeError):raise BridgeError('invalid_request','A canonical job/profile UUID is required') from None

def atomic(path,value):
    data=(json.dumps(value,sort_keys=True,separators=(',',':'))+'\n').encode()
    temporary=path.with_name('.'+path.name+'.'+uuid.uuid4().hex)
    fd=os.open(temporary,os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600)
    try:
        with os.fdopen(fd,'wb') as stream:stream.write(data);stream.flush();os.fsync(stream.fileno())
        os.replace(temporary,path)
    finally:temporary.unlink(missing_ok=True)

def read(path):
    fd=os.open(path,os.O_RDONLY|os.O_NOFOLLOW|os.O_NONBLOCK)
    with os.fdopen(fd,'rb') as stream:
        info=os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_uid!=os.getuid() or info.st_mode&0o777!=0o600 or info.st_nlink!=1 or info.st_size>1024*1024:raise BridgeError('unsafe_state_path','Private owned download metadata required')
        value=json.load(stream)
    if not isinstance(value,dict):raise BridgeError('invalid_download_state','Download metadata is invalid')
    return value

def profile_root(profile,store='steam'):
    current=state_root()
    for component in ['Profiles',uid(profile),'Stores',store,'DownloadQueue']:current=private_directory(current/component)
    return current

def paths(profile,job,store='steam'):
    root=profile_root(profile,store);job=uid(job);return root/(job+'.json'),root/(job+'.lock'),root/(job+'.run.lock')

def load(profile,job,store='steam'):
    path,_,_=paths(profile,job,store)
    try:value=read(path)
    except FileNotFoundError:
        if store!='steam':
            path_steam,_,_=paths(profile,job,'steam')
            try:value=read(path_steam)
            except FileNotFoundError:raise BridgeError('download_not_found','This profile has no such download') from None
        else:
            raise BridgeError('download_not_found','This profile has no such download') from None
    if value.get('schema')!=1 or value.get('jobID')!=uid(job) or value.get('profileID')!=uid(profile):raise BridgeError('invalid_download_state','Download ownership does not match')
    return value

def mutate(profile,job,callback,store='steam'):
    path,lock,_=paths(profile,job,store)
    with file_lock(lock,fcntl.LOCK_EX,nonblocking=False):
        value=load(profile,job,store);callback(value);value['sequence']+=1;value['updatedAt']=time.time();atomic(path,value);return value

def busy(profile,job,store='steam'):
    _,_,lock=paths(profile,job,store)
    try:
        with file_lock(lock,fcntl.LOCK_EX,'download_busy','Download worker is still active'):return False
    except BridgeError as error:
        if error.code=='download_busy':return True
        raise

def dto(value):
    allowed=['jobID','profileID','gameID','platform','variantID','installDir','state','phase','sequence','createdAt','updatedAt','bytesCompleted','bytesTotal','networkBytesReceived','errorCode','retryable','attempts','installedVariant','launchCandidates','launchSelectionRequired','antiCheat','downloadComplete','executionVerified','storageReservationID','desiredState','pauseReason','autoResume','plannedDownloadBytes','plannedInstalledBytes']
    result={key:value.get(key) for key in allowed if key in value};result['store']=value.get('store','steam')
    completed=value.get('bytesCompleted');total=value.get('bytesTotal')
    result['fraction']=None if completed is None or not total else min(completed/total,1.0 if value['state']=='completed' else 0.999999)
    return result

def installation(value):
    if not isinstance(value,str) or not value.startswith('/') or '\0' in value:raise BridgeError('invalid_path','Choose an absolute game installation directory')
    root=pathlib.Path(value).resolve();data=state_root()
    for name in ['Profiles','InstallLocks','Migration','Runtimes','Tools']:
        reserved=(data/name).resolve()
        if root.is_relative_to(reserved) or reserved.is_relative_to(root):raise BridgeError('invalid_path','Game content cannot overlap profile, engine or lock state')
    if root==pathlib.Path(root.anchor):raise BridgeError('invalid_path','A filesystem root cannot be a game installation')
    root.mkdir(parents=True,exist_ok=True)
    if not root.is_dir():raise BridgeError('invalid_path','Game installation must be a directory')
    return root

def validate_tree(target):
    cache=target/'.DepotDownloader'
    if cache.is_symlink():raise BridgeError('unsafe_installation','The depot cache cannot be an alias')
    for entry in target.rglob('*'):
        info=entry.lstat()
        if stat.S_ISLNK(info.st_mode):
            if not entry.resolve().is_relative_to(target):raise BridgeError('unsafe_installation','An installation alias leaves the game folder')
        elif stat.S_ISREG(info.st_mode) and info.st_nlink!=1:raise BridgeError('unsafe_installation','Hardlinked game files must be separated before updating')

def clean_metadata(value):
    if not isinstance(value,dict):return {}
    result={'launch':value.get('launch',[])}
    for k in ('namespace','catalogItemId','appName'):
        if k in value:result[k]=value[k]
    encoded=json.dumps(result)
    if len(encoded)>128*1024:raise BridgeError('invalid_launch_metadata','Launch metadata is too large')
    return result

def login_id(job):
    root=private_directory(state_root()/'DownloadCoordination')
    with file_lock(root/'loginids.lock',fcntl.LOCK_EX,nonblocking=False):
        path=root/'loginids.json'
        try:record=read(path)
        except FileNotFoundError:record={'schema':1,'next':1,'jobs':{}}
        if record.get('schema')!=1 or not isinstance(record.get('jobs'),dict):raise BridgeError('invalid_download_state','Download identity registry is invalid')
        if job not in record['jobs']:
            value=record.get('next')
            if type(value)is not int or not 0<value<=0x0fffffff:raise BridgeError('download_limit','Download identity space is exhausted')
            record['jobs'][job]=0xD0000000|value;record['next']=value+1;atomic(path,record)
        return record['jobs'][job]

def prepare(request):
    options=request.get('options',{});profile=uid(request.get('profileID'));game=str(options.get('gameID',''))
    store=request.get('store','steam')
    if store not in ('steam','epic'):raise BridgeError('invalid_store','Unsupported storefront for downloads')
    if store=='steam':
        if not game.isascii() or not game.isdecimal() or not 0<int(game)<=0xffffffff:raise BridgeError('invalid_game_id','Steam gameID must be a nonzero uint32')
    else:
        if not game.isascii() or not game or len(game)>256 or any(c in game for c in '\0\r\n/\\'):raise BridgeError('invalid_game_id','Epic gameID must be valid identifier')
    platform=options.get('platform','windows')
    if platform not in ('windows','macOS'):raise BridgeError('invalid_platform','Choose Windows or macOS')
    variant=options.get('variantID')
    if variant is not None and (not isinstance(variant,str) or not variant or len(variant.encode())>256 or any(ord(char)<32 for char in variant)):
        raise BridgeError('invalid_platform','Invalid installation edition')
    reservation=options.get('storageReservationID')
    if reservation is not None:reservation=uid(reservation)
    plan=install_plan(options,fresh=True) if store=='steam' else normalize_epic(options,fresh=True)
    if reservation is not None:install_preflight({'store':store,'gameID':game,'platform':platform,'profileID':profile,'jobID':None,'installDir':options.get('installDir'),'storageReservationID':reservation,'expectedInstallPlan':plan})
    target=installation(options.get('installDir'));root=profile_root(profile,store)
    with file_lock(root/'queue.lock',fcntl.LOCK_EX,nonblocking=False):
        for path in root.glob('*.json'):
            value=read(path)
            if value.get('gameID')==game and value.get('platform')==platform and value.get('installDir')==str(target) and value.get('state') not in ('completed','cancelled'):
                if reservation is not None and(value.get('storageReservationID')!=reservation or value.get('expectedInstallPlan')!=plan):raise BridgeError('download_plan_conflict','An existing job uses a different storage reservation or content selection')
                return {'job':dto(value)}
        job=str(uuid.uuid4());now=time.time()
        value={'schema':1,'jobID':job,'profileID':profile,'store':store,'gameID':game,'platform':platform,'installDir':str(target),'installationIdentity':list(identity(target)),'loginID':login_id(job) if store=='steam' else None,
               'metadata':clean_metadata(options.get('metadata',{})),'state':'queued','desiredState':'run','phase':'queued','sequence':0,'createdAt':now,'updatedAt':now,'bytesCompleted':0,'bytesTotal':plan['installedBytes']if plan else None,'networkBytesReceived':0,'retryable':False,'attempts':0,'autoResume':False,'pauseReason':None}
        if reservation is not None:
            value['storageReservationID']=reservation
            fd=os.open(target,os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW)
            try:
                status=os.fstat(fd)
                if [status.st_dev,status.st_ino]!=value['installationIdentity']:
                    raise BridgeError('installation_changed','Installation directory changed during preparation')
                volume=volume_uuid_for_fd(fd)
                if volume:value['installationVolumeUUID']=volume
            finally:os.close(fd)
        if variant is not None:value['variantID']=variant
        if plan is not None:
            value.update(expectedInstallPlan=plan,plannedDownloadBytes=plan['downloadBytes'],plannedInstalledBytes=plan['installedBytes'])
            if store=='steam':value.update(planFingerprint=plan['fingerprint'],selectedManifests=expected_manifests(plan))
        atomic(root/(job+'.json'),value)
    return {'job':dto(value)}

def control(request):
    profile=uid(request['profileID']);job=uid(request.get('options',{}).get('jobID'));action=request.get('options',{}).get('action')
    store=request.get('store','steam')
    if action not in ('pause','resume','cancel','retry'):raise BridgeError('invalid_request','Unknown download control')
    reason=request.get('options',{}).get('reason','manual')
    expected_attempt=request.get('options',{}).get('expectedAttempt')
    if expected_attempt is not None and(type(expected_attempt)is not int or expected_attempt<0):raise BridgeError('invalid_request','Invalid download attempt')
    if reason not in ('manual','app_exit','game','automatic'):raise BridgeError('invalid_request','Unknown download control reason')
    if action=='pause'and reason=='automatic':raise BridgeError('invalid_request','An automatic pause requires its cause')
    val=load(profile,job,store);store=val.get('store',store)
    running=busy(profile,job,store)
    def update(value):
        if value['state']=='completed':return
        if action in ('resume','retry'):
            if reason=='automatic':
                eligible=(value['state']in('paused','pausing','interrupted')and value.get('autoResume')is True and value.get('pauseReason')in('app_exit','game'))or(value.get('desiredState')=='run'and value['state']in('interrupted','authorization_required'))
                if not eligible or value['state']=='cancelled':return
            if running:raise BridgeError('download_busy','Wait for the current worker to finish stopping')
            value.update(state='queued',desiredState='run',phase='queued',errorCode=None,retryable=False,pauseReason=None,autoResume=False)
        else:
            if action=='pause'and reason=='app_exit'and expected_attempt is not None and value.get('attempts',0)!=expected_attempt:return
            if action=='pause'and reason in('app_exit','game')and value.get('desiredState')!='run':return
            if value['state']=='cancelled'and action=='pause':return
            desired='paused' if action=='pause' else 'cancelled'
            value.update(desiredState=desired,state=('pausing' if action=='pause' else 'cancelling') if running else desired,phase=desired,
                         pauseReason=reason if action=='pause'else None,autoResume=action=='pause'and reason in('app_exit','game'))
    return {'job':dto(mutate(profile,job,update,store))}

def manifest_map(path,allow_invalid=False):
    source=path/'.DepotDownloader/depot.config';info=source.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size>1024*1024:raise ValueError()
    decompressor=zlib.decompressobj(-15);data=decompressor.decompress(source.read_bytes(),1024*1024+1)
    if len(data)>1024*1024 or not decompressor.eof:raise ValueError()
    def number(at):
        result=0
        for count in range(10):
            if at>=len(data):raise ValueError()
            byte=data[at];at+=1;result|=(byte&127)<<(count*7)
            if byte<128:return result,at
        raise ValueError()
    result={};at=0
    while at<len(data):
        tag,at=number(at);length,at=number(at);end=at+length
        if tag!=10 or end>len(data):raise ValueError()
        depot=manifest=None
        while at<end:
            key,at=number(at);value,at=number(at)
            if key==8:depot=value
            elif key==16:manifest=value
            else:raise ValueError()
        if at!=end or not depot or manifest is None or (not allow_invalid and manifest in (0,2**64-1)):raise ValueError()
        result[str(depot)]=str(manifest)
    return result

def recover_cache(target):
    cache=target/'.DepotDownloader';cache.mkdir(exist_ok=True)
    source=cache/'depot.config'
    if not source.exists():return
    try:manifest_map(target,allow_invalid=True)
    except (ValueError,zlib.error,OSError):
        info=source.lstat()
        if not stat.S_ISREG(info.st_mode) or info.st_uid!=os.getuid() or info.st_nlink!=1 or info.st_size>1024*1024:raise BridgeError('unsafe_installation','Depot cache recovery requires an owned regular metadata file')
        archive=cache/'ready-recovery';archive.mkdir(mode=0o700,exist_ok=True)
        if archive.is_symlink():raise BridgeError('unsafe_installation','Depot recovery cannot be an alias')
        os.rename(source,archive/(uuid.uuid4().hex+'.depot.config'))

def verify_job_directory(value, target):
    """Device numbers change on remount. Always pin the original directory inode."""
    device, inode = value['installationIdentity']
    if value.get('installationVolumeUUID'):
        try:
            fd = os.open(target, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
            try:
                if volume_uuid_for_fd(fd) != value['installationVolumeUUID']:
                    raise BridgeError('installation_changed', 'The original installation volume is unavailable')
                device = os.fstat(fd).st_dev
            finally:
                os.close(fd)
        except OSError:
            raise BridgeError('installation_changed', 'Installation directory unavailable') from None
    verify_installation(target, (device, inode))


def verify_completion(value):
    from backend import profile_config,game_config
    from launch_resolver import epic_installation_record, resolve_installed_launch
    store=value.get('store','steam')
    target=pathlib.Path(value['installDir']);verify_job_directory(value,target)
    request={'store':store,'profileID':value['profileID'],'options':{'gameID':value['gameID'],'platform':value['platform'],'metadata':value.get('metadata',{})}}
    config=game_config(request,profile_config(request))
    verified_bundles=[]
    if store=='epic':
        entry=epic_installation_record(request,config,config,target)
        if entry is None or entry.get('needs_verification') is not False:
            raise BridgeError('download_incomplete','Legendary did not confirm a complete installation of this edition')
    if store=='steam':
        expected=value.get('_completedManifests')
        if not isinstance(expected,dict) or not expected:raise BridgeError('download_incomplete','The engine did not verify selected depot manifests')
        pinned=install_plan({'gameID':value['gameID'],'platform':value['platform'],'storageReservationID':value.get('storageReservationID'),'expectedInstallPlan':value.get('expectedInstallPlan')})
        if pinned is not None and expected!=expected_manifests(pinned):raise BridgeError('download_incomplete','The engine completed a different depot selection')
        manifests=[]
        try:
            actual=manifest_map(target)
            if any(actual.get(str(depot))!=str(manifest) for depot,manifest in expected.items()):raise ValueError()
            for depot,manifest in expected.items():
                cache=target/'.DepotDownloader';binary=cache/(str(depot)+'_'+str(manifest)+'.manifest');checksum=cache/(binary.name+'.sha')
                if cache.resolve()!=cache or not binary.is_file() or binary.is_symlink() or checksum.is_symlink() or binary.stat().st_size>64*1024*1024 or checksum.stat().st_size!=20:raise ValueError()
                data=binary.read_bytes()
                if hashlib.sha1(data).digest()!=checksum.read_bytes():raise ValueError()
                if value['platform']=='macOS':manifests.append((depot,manifest,data))
        except (OSError,ValueError):raise BridgeError('download_incomplete','Selected depot manifest verification failed') from None
        if value['platform']=='macOS':
            from ready_installation import finalize_macos
            verified_bundles=finalize_macos(target,manifests)
    resolved=resolve_installed_launch(request,config,config,target,verified_bundles)
    result={**{key:resolved.get(key) for key in ['installedVariant','launchCandidates','launchSelectionRequired']},'_installationFinalizationVersion':1}
    if value['platform']=='windows':
        result.update(anticheat_result(value,target,result))
    return result

def anticheat_result(value,target,launch):
    selected=launch.get('installedVariant')
    candidates=launch.get('launchCandidates') or []
    report,*candidate_reports=scan_launches(target,value.get('store','steam'),[selected,*candidates])
    return {'antiCheat':report,'_antiCheatScanVersion':ANTICHEAT_SCAN_VERSION,
            'installedVariant':{**selected,'antiCheat':report} if isinstance(selected,dict) else selected,
            'launchCandidates':[{**item,'antiCheat':candidate_reports[index]}
                                for index,item in enumerate(candidates)]}

def finalize(profile,job,store='steam'):
    value=load(profile,job,store);store=value.get('store',store)
    if value['state']!='verifying' or not value.get('_completedManifests') or value.get('_engineExitConfirmed') is not True:return value
    if value.get('desiredState')!='run':return mutate(profile,job,lambda current:current.update(state=current['desiredState'],phase=current['desiredState']),store)
    target=pathlib.Path(value['installDir'])
    try:
        with installation_lease(target):
            result=verify_completion(value)
            def complete(current):
                if current.get('desiredState')!='run':return
                current.update(result,state='completed',phase='completed',downloadComplete=True,executionVerified=False,bytesCompleted=current.get('bytesTotal'),errorCode=None,retryable=False)
            return mutate(profile,job,complete,store)
    except BridgeError as error:
        if error.code=='installation_busy':return value
        return mutate(profile,job,lambda current:current.update(state='failed',phase='verification_failed',errorCode=error.code,retryable=False),store)

def status(request):
    profile=uid(request['profileID']);job=uid(request.get('options',{}).get('jobID'))
    store=request.get('store','steam')
    value=load(profile,job,store);store=value.get('store',store)
    if not busy(profile,job,store):
        if value['state'] in ACTIVE and not (value.get('_completedManifests') and value.get('_engineExitConfirmed')):
            desired=value.get('desiredState');state=desired if desired in ('paused','cancelled') else 'interrupted'
            value=mutate(profile,job,lambda current:current.update(state=state,phase=state,errorCode='worker_interrupted' if state=='interrupted' else None,retryable=False),store)
        value=finalize(profile,job,store)
        needs_native_repair=value['platform']=='macOS' and value.get('_installationFinalizationVersion',0)<1
        needs_anticheat_scan=value['platform']=='windows' and value.get('_antiCheatScanVersion',0)<ANTICHEAT_SCAN_VERSION
        if value['state']=='completed' and value.get('downloadComplete')is True and value.get('_engineExitConfirmed')is True and (needs_native_repair or needs_anticheat_scan):
            try:
                target=pathlib.Path(value['installDir'])
                with installation_lease(target):
                    verify_job_directory(value,target)
                    resolved=verify_completion(value) if needs_native_repair else anticheat_result(value,target,value)
                    def repaired(current):
                        if current['sequence']!=value['sequence']:raise BridgeError('download_busy','Download changed during finalization')
                        current.update(resolved,errorCode=None)
                    value=mutate(profile,job,repaired,store)
            except BridgeError as error:
                if error.code not in ('installation_busy','download_busy'):
                    value=mutate(profile,job,lambda current:current.update(errorCode=error.code),store)
    elif value['state'] in ('paused','cancelled'):
        value={**value,'state':'pausing' if value['state']=='paused' else 'cancelling'}
    return {'job':dto(value)}

def list_jobs(request):
    jobs=[]
    store=request.get('store','steam')
    for path in profile_root(request['profileID'],store).glob('*.json'):
        if path.name.endswith('.run.lock') or path.name.endswith('.lock'): continue
        try:
            jobs.append(status({**request,'store':store,'options':{'jobID':path.stem}})['job'])
        except BridgeError: pass
    return {'jobs':sorted(jobs,key=lambda value:value['createdAt'])}

def numeric(value):return type(value)is int and 0<=value<=0x7fffffffffffffff

def progress(profile,job,event,store='steam'):
    kind=event.get('kind')
    if kind=='error':
        code=event.get('code');return code if code in ENGINE_ERRORS else 'download_failed'
    if kind not in ('plan','progress','completed'):return None
    total=event.get('totalBytes');done=event.get('completedBytes');network=event.get('networkBytesReceived')
    if not all(numeric(v) for v in [total,done,network]) or done>total:raise BridgeError('engine_protocol_error','Invalid numeric download progress')
    def update(value):
        phase=event.get('phase')
        value.update(bytesTotal=total,bytesCompleted=done,networkBytesReceived=network,phase=phase if phase in ('verifying','downloading') else ('verifying' if kind=='plan' else 'downloading'))
        if kind=='completed':
            manifests=event.get('manifests')
            if done!=total or not isinstance(manifests,dict) or not manifests or any(not str(k).isdecimal() or not str(v).isdecimal() or not 0<int(k)<=0xffffffff or not 0<int(v)<2**64-1 for k,v in manifests.items()):raise BridgeError('engine_protocol_error','Invalid completed manifest set')
            value.update(state='verifying',phase='verifying',_completedManifests={str(k):str(v) for k,v in manifests.items()})
    value=mutate(profile,job,update,store);emit('progress',phase=value['phase'],job=dto(value));return None

def stop_engine(process):
    if process.poll() is not None:return
    process.terminate()
    try:process.wait(timeout=1)
    except subprocess.TimeoutExpired:process.kill();process.wait(timeout=1)

def run_job(request,engine_factory=None):
    from backend import prepare_download,profile_config,game_config
    profile=uid(request['profileID']);job=uid(request.get('options',{}).get('jobID'))
    store=request.get('store','steam')
    value=load(profile,job,store);store=value.get('store',store)
    _,_,run_lock=paths(profile,job,store)
    with file_lock(run_lock,fcntl.LOCK_EX,'download_busy','This download already has an active worker') as run_fd:
        value=load(profile,job,store)
        if value['state']=='completed':return {'job':dto(value),**{key:value[key] for key in ['installedVariant','launchCandidates','launchSelectionRequired'] if key in value}}
        if value['desiredState']!='run':return {'job':dto(value)}
        target=pathlib.Path(value['installDir'])
        try:
            verify_job_directory(value,target);validate_tree(target)
            install_preflight(value)
        except BridgeError as error:
            mutate(profile,job,lambda current:current.update(state='failed',phase='failed',errorCode=error.code,retryable=False),store);raise
        credentials=request.get('credentials',{})
        if store=='steam':
            if not credentials.get('username') or not credentials.get('refresh_token'):raise BridgeError('authentication_required','Steam credentials are required to resume')
        elif store=='epic':
            if not credentials.get('access_token') and not credentials.get('refresh_token'):raise BridgeError('authentication_required','Epic credentials are required to resume')
        run_request={'operation':'download','store':store,'profileID':profile,'credentials':credentials,'options':{'gameID':value['gameID'],'platform':value['platform'],'installDir':str(target),'metadata':value.get('metadata',{}),'downloadJobID':job}}
        if store=='steam':run_request['options']['downloadLoginID']=value.get('loginID')
        elif value.get('attempts',0)>0:run_request['options']['recoverEpicInstall']=True
        for field in('storageReservationID','expectedInstallPlan'):
            if field in value:run_request['options'][field]=value[field]
        config=game_config(run_request,profile_config(run_request));cache=private_directory(config/value['platform'])
        def starting(current):
            current.update(state='preparing',phase='preparing',networkBytesReceived=0,errorCode=None,retryable=False,attempts=current['attempts']+1);current.pop('_completedManifests',None);current.pop('_engineExitConfirmed',None)
        mutate(profile,job,starting,store);code=None;engine_error=None;stopped=None;process=None;refreshed=None
        try:
            with installation_lease(target) as lease,file_lock(cache/'operation.lock',fcntl.LOCK_EX,'store_busy','This game/platform already has an engine') as cache_fd:
                verify_job_directory(value,target)
                install_preflight(value)
                if store=='steam':
                    recover_cache(target)
                with tempfile.TemporaryDirectory(prefix='ready-download-auth-',dir=os.getenv('READY_STORE_SECRET_PARENT')) as temp:
                    secret=pathlib.Path(temp);secret.chmod(0o700)
                    factory=engine_factory or prepare_download
                    args,environment,private_input,_=factory(run_request,config,secret)
                    if store=='steam' and engine_factory is None:
                        marker=pathlib.Path(args[1]).parent/'.ready-download-protocol.json'
                        if marker.is_symlink() or not marker.is_file() or marker.stat().st_size>4096:raise BridgeError('engine_protocol_required','Install the source-built structured Steam downloader before starting a job')
                        protocol=json.loads(marker.read_text())
                        if protocol.get('schema')!=1 or protocol.get('protocol')!='READY_DOWNLOAD_V1':raise BridgeError('engine_protocol_required','Unsupported Steam download engine protocol')
                    environment={**environment,'READY_DOWNLOAD_PROGRESS_JSON':'1'}
                    # Legendary's progress logger writes to stderr. Keep it
                    # on the private parser pipe; only numeric events leave the bridge.
                    errors=subprocess.STDOUT if store=='epic' else subprocess.DEVNULL
                    process=subprocess.Popen(args,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=errors,env=environment,pass_fds=lease.fds+(cache_fd,run_fd),start_new_session=False)
                    if private_input:
                        process.stdin.write(private_input.encode() if isinstance(private_input,str) else private_input)
                    process.stdin.close()
                    selector=selectors.DefaultSelector();selector.register(process.stdout,selectors.EVENT_READ);buffer=b'';eof=False
                    mutate(profile,job,lambda current:current.update(state='downloading',phase='preparing'),store)
                    while not eof or process.poll() is None:
                        desired=load(profile,job,store).get('desiredState')
                        if desired in ('paused','cancelled'):
                            stopped=desired;stop_engine(process);break
                        for key,_ in selector.select(.1):
                            chunk=os.read(key.fd,16384)
                            if not chunk:eof=True;selector.unregister(key.fileobj);continue
                            buffer+=chunk
                            if len(buffer)>65536 and b'\n' not in buffer:buffer=b''
                            while b'\n' in buffer:
                                line,buffer=buffer.split(b'\n',1)
                                if len(line)>65536:continue
                                line_str=line.decode('utf-8',errors='replace')
                                if store=='steam':
                                    if not line.startswith(PREFIX):continue
                                    try:event=json.loads(line[len(PREFIX):])
                                    except (ValueError,UnicodeDecodeError):raise BridgeError('engine_protocol_error','Malformed structured download progress') from None
                                    if not isinstance(event,dict):raise BridgeError('engine_protocol_error','Malformed download progress')
                                    observed=progress(profile,job,event,store)
                                    if observed and (engine_error is None or engine_error in ('download_failed','engine_cancelled')):engine_error=observed
                                elif store=='epic':
                                    if line_str=='READY_EPIC_RECOVERY_UNCONFIRMED':
                                        engine_error='epic_recovery_unconfirmed'
                                    if line_str.startswith('READY_EPIC_VERIFIED '):
                                        total=line_str.removeprefix('READY_EPIC_VERIFIED ')
                                        if total.isdecimal() and len(total) <= 19:
                                            def recovered(current):
                                                current.update(phase='verifying',bytesCompleted=min(int(total),current.get('plannedInstalledBytes') or int(total)))
                                            val=mutate(profile,job,recovered,store)
                                            emit('progress',phase='verifying',job=dto(val))
                                    if 'Login failed' in line_str or 'No saved credentials' in line_str:
                                        engine_error='authentication_required'
                                    m=re.search(r'Downloaded: ([0-9]{1,14}(?:\.[0-9]{1,2})?) MiB, Written: ([0-9]{1,14}(?:\.[0-9]{1,2})?) MiB',line_str)
                                    if m:
                                        network,written=(int(float(part)*1024*1024) for part in m.groups())
                                        tot=value.get('plannedInstalledBytes')
                                        def update_p(cur):
                                            cur.update(bytesCompleted=min(tot,written) if tot is not None else written,
                                                       bytesTotal=tot,networkBytesReceived=network,phase='downloading')
                                        val=mutate(profile,job,update_p,store)
                                        emit('progress',phase='downloading',job=dto(val))
                    code=process.wait();selector.close()
                    verify_installation(target,lease.identity)
                    if store=='epic':
                        from backend import legendary_credentials,transfer_legendary_cache
                        refreshed=legendary_credentials(secret/'legendary-config',credentials)
                        transfer_legendary_cache(secret/'legendary-config',config/value['platform'])
        except KeyboardInterrupt:
            if process:stop_engine(process)
            mutate(profile,job,lambda current:current.update(state='interrupted',phase='interrupted',errorCode='worker_interrupted',retryable=False),store);raise
        except BridgeError as error:
            if process:stop_engine(process)
            mutate(profile,job,lambda current:current.update(state='failed',phase='failed',errorCode=error.code,retryable=False),store);raise
        except (OSError,ValueError,subprocess.SubprocessError):
            if process:stop_engine(process)
            mutate(profile,job,lambda current:current.update(state='failed',phase='failed',errorCode='local_io',retryable=False),store);raise BridgeError('local_io','The download could not safely continue') from None
        finally:
            if process and process.stdout:process.stdout.close()
        if stopped:
            value=mutate(profile,job,lambda current:current.update(state=stopped,phase=stopped,errorCode=None,retryable=False),store)
        elif code!=0:
            error=engine_error or 'download_failed';state='retry_wait' if error in NETWORK_ERRORS else 'authorization_required' if error=='authentication_required' else 'failed'
            value=mutate(profile,job,lambda current:current.update(state=state,phase=state,errorCode=error,retryable=error in NETWORK_ERRORS),store)
        else:
            value=load(profile,job,store)
            if store=='steam' and not value.get('_completedManifests'):
                value=mutate(profile,job,lambda current:current.update(state='failed',phase='failed',errorCode='engine_protocol_required',retryable=False),store)
            else:
                mutate(profile,job,lambda current:current.update(state='verifying',phase='verifying',_engineExitConfirmed=True,_completedManifests={'epic':'1'} if store=='epic' else current.get('_completedManifests')),store)
                value=finalize(profile,job,store)
        result={'job':dto(value),**{key:value[key] for key in ['installedVariant','launchCandidates','launchSelectionRequired'] if key in value}}
        if refreshed is not None:result['credentials']=refreshed
        return result

def resolve_launch(request):
    """Repair completed content using fresh store launch entries, without CDN I/O.

    Revalidate the original pinned manifest set and confined executable headers.
    No executable is inferred from its filename or directory enumeration.
    """
    profile=uid(request['profileID']);options=request.get('options',{});job=uid(options.get('jobID'))
    store=request.get('store','steam')
    value=load(profile,job,store);store=value.get('store',store)
    if value.get('state')!='completed'or value.get('downloadComplete')is not True or value.get('_engineExitConfirmed')is not True or busy(profile,job,store):raise BridgeError('download_incomplete','Only completed verified content can resolve a launch entry')
    if isinstance(value.get('installedVariant'),dict):return {'job':dto(value)}
    metadata=options.get('metadata');launch=metadata.get('launch')if isinstance(metadata,dict)else None
    if store=='steam' and (not isinstance(launch,list)or not 0<len(launch)<=256 or len(json.dumps(launch).encode())>512*1024):raise BridgeError('invalid_launch_metadata','Fresh store launch entries are required')
    candidate={**value,'metadata':{**value.get('metadata',{}),'launch':launch}} if store=='steam' else value
    with installation_lease(pathlib.Path(value['installDir'])):
        resolved=verify_completion(candidate)
        if not isinstance(resolved.get('installedVariant'),dict):raise BridgeError('launch_metadata_unresolved','Store launch metadata did not identify one installed executable')
        def update(current):
            if current['state']!='completed'or current['sequence']!=value['sequence']:raise BridgeError('download_busy','Download state changed during launch resolution')
            current.update(metadata=candidate['metadata'],**resolved)
        value=mutate(profile,job,update,store)
    return {'job':dto(value)}

def dispatch(request):
    operation=request['operation']
    if operation=='download_prepare':return prepare(request)
    if operation=='download_control':return control(request)
    if operation=='download_status':return status(request)
    if operation=='download_list':return list_jobs(request)
    if operation=='download_run':return run_job(request)
    if operation=='download_resolve_launch':return resolve_launch(request)
    raise BridgeError('unsupported_operation','Unsupported download operation')

def legacy_download(request):
    value=prepare(request)['job'];result=run_job({**request,'options':{'jobID':value['jobID']}})
    job=result['job']
    if job['state']!='completed':raise BridgeError(job.get('errorCode') or 'download_incomplete','The download is not complete; partial game files and resume cache are retained')
    return {**result,'installDir':job['installDir'],'downloadComplete':True,'executionVerified':False}
