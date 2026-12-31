# SPDX-License-Identifier: GPL-3.0-only
"""Pinned Steam manifest selection and read-only managed-volume admission.

A plan qualifies depot payload totals, not physical allocation/peak or wire
traffic. DepotDownloader still performs its own account/depot permission checks.
"""
import contextlib,datetime,fcntl,hashlib,json,os,pathlib,re,stat,sys,time,uuid
from bridge import BridgeError
from state_paths import state_root
U64=2**64-1

def fail(code='invalid_install_plan',field=None):
    message={'unsafe_installation':'La cartella di installazione non corrisponde alla libreria registrata','invalid_storage_reservation':'La prenotazione dello spazio non è valida','unsafe_storage_registry':'Il registro delle librerie non è accessibile in modo sicuro','disk_full':'Spazio disponibile insufficiente'}.get(code,'È necessario un piano di installazione verificato e aggiornato')+' ['+code+']'
    if field:message+=' ('+field+')'
    raise BridgeError(code,message)
def uint(value,maximum=U64,positive=False,field=None):
    if type(value)is not int or not (0<value<=maximum if positive else 0<=value<=maximum):fail(field=field)
    return value

def normalize(options,*,fresh=False,now=None):
    plan=options.get('expectedInstallPlan');managed=options.get('storageReservationID')is not None
    if plan is None:
        if managed:fail('install_plan_required',field='expectedInstallPlan')
        return None
    if not isinstance(plan,dict):fail(field='expectedInstallPlan')
    game=str(options.get('gameID',''));platform=options.get('platform','windows')
    if not re.fullmatch(r'[1-9][0-9]{0,9}',game)or int(game)>0xffffffff or platform not in('windows','macOS'):fail(field='gameID/platform')
    if 'appID'in plan and (type(plan['appID'])is not int or plan['appID']!=int(game)):fail(field='appID')
    for field,expected in [('platform',platform),('branch','public'),('language','english'),('architecture','64'),('verified',True),('status','available'),('source','steam_pics'),('basis','selected_depot_payload_totals')]:
        if (plan.get(field)is not True if field=='verified' else plan.get(field)!=expected):fail(field=field)
    try:
        stamp=datetime.datetime.fromisoformat(plan['calculatedAt'].replace('Z','+00:00'))
        if stamp.tzinfo is None:fail(field='calculatedAt')
        age=(time.time()if now is None else now)-stamp.timestamp()
        if age < -300 or(fresh and age>3600):fail('stale_install_plan',field='calculatedAt')
    except(ValueError,TypeError,KeyError,AttributeError):fail(field='calculatedAt')
    depots=plan.get('selectedDepots')
    if not isinstance(depots,list)or not 0<len(depots)<=256 or type(plan.get('selectedDepotCount'))is not int or plan['selectedDepotCount']!=len(depots):fail(field='selectedDepots/selectedDepotCount')
    selected=[];seen=set();download=installed=0
    for depot in depots:
        if not isinstance(depot,dict):fail()
        d=uint(depot.get('depotID'),0xffffffff,True,field='depotID');source=uint(depot.get('sourceAppID'),0xffffffff,True,field='sourceAppID');manifest=uint(depot.get('manifestID'),U64-1,True,field='manifestID')
        if d in seen:fail()
        seen.add(d);compressed=uint(depot.get('downloadBytes'),field='depot.downloadBytes');size=uint(depot.get('installedBytes'),field='depot.installedBytes')
        download+=compressed;installed+=size
        if download>U64 or installed>U64:fail()
        selected.append(dict(depotID=d,sourceAppID=source,manifestID=manifest,downloadBytes=compressed,installedBytes=size))
    if uint(plan.get('downloadBytes'),field='downloadBytes')!=download or uint(plan.get('installedBytes'),field='installedBytes')!=installed:fail(field='payload totals')
    selected.sort(key=lambda x:x['depotID'])
    hashed={'AppID':int(game),'Platform':platform,'Branch':'public','Language':'english','Architecture':'64','depots':[dict(DepotID=x['depotID'],SourceAppID=x['sourceAppID'],ManifestID=x['manifestID'],DownloadBytes=x['downloadBytes'],InstalledBytes=x['installedBytes'])for x in selected]}
    fingerprint=hashlib.sha256(json.dumps(hashed,separators=(',',':')).encode()).hexdigest()
    if plan.get('fingerprint')!=fingerprint:fail(field='fingerprint')
    return dict(platform=platform,branch='public',language='english',architecture='64',verified=True,status='available',source='steam_pics',basis='selected_depot_payload_totals',downloadBytes=download,installedBytes=installed,selectedDepotCount=len(selected),selectedDepots=selected,fingerprint=fingerprint,calculatedAt=plan['calculatedAt'])

def normalize_epic(options, *, fresh=False):
    plan = options.get('expectedInstallPlan')
    if plan is None:
        # Older Epic queue records retain their original Core reservation.
        if fresh and options.get('storageReservationID') is not None:
            fail('install_plan_required', field='expectedInstallPlan')
        return None
    expected = {'store': 'epic', 'gameID': options.get('gameID'), 'platform': options.get('platform'),
                'source': 'legendary_manifest', 'status': 'available'}
    if not isinstance(plan, dict) or plan.get('verified') is not True:
        fail(field='Epic installation plan')
    for key, value in expected.items():
        if plan.get(key) != value:
            fail(field=key)
    return {**expected, 'verified': True, 'installedBytes': uint(plan.get('installedBytes'), field='installedBytes'),
            'downloadBytes': uint(plan.get('downloadBytes'), field='downloadBytes')}

def pinned_arguments(options):
    plan=normalize(options)
    if plan is None:return []
    # Lists are positional pairs in the pinned engine; do not repeat -depot.
    return ['-depot',*[str(x['depotID'])for x in plan['selectedDepots']],'-manifest',*[str(x['manifestID'])for x in plan['selectedDepots']]]

def expected_manifests(plan):
    return {str(x['depotID']):str(x['manifestID'])for x in plan['selectedDepots']}

def canonical_directory(path,field="directory"):
    try:
        path=pathlib.Path(path)
        if not path.is_absolute()or path==pathlib.Path('/')or path.resolve(strict=True)!=path or any(p.is_symlink()for p in(path,*path.parents)):fail('unsafe_installation',field=field)
        return os.open(path,os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW|os.O_CLOEXEC)
    except(OSError,ValueError,TypeError,RuntimeError):fail('unsafe_installation',field=field)

def managed_directory(directory,relative):
    """Follow the registered components using directory FDs, never aliases.

    APFS can preserve Steam/steam spelling differently from the registry. The
    actual directory identity, rather than a case-sensitive path string, binds
    admission. Case-sensitive volumes still require the exact registered entry.
    """
    fd=os.dup(directory)
    try:
        for component in relative.split('/'):
            child=os.open(component,os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW|os.O_CLOEXEC,dir_fd=fd)
            os.close(fd);fd=child
        return fd
    except(OSError,ValueError,TypeError):
        os.close(fd);fail('unsafe_installation',field='managed relative path')

def private_file(directory,name):
    fd=os.open(name,os.O_RDONLY|os.O_NOFOLLOW|os.O_CLOEXEC,dir_fd=directory)
    s=os.fstat(fd)
    if not stat.S_ISREG(s.st_mode)or s.st_uid!=os.getuid()or stat.S_IMODE(s.st_mode)!=0o600 or s.st_nlink!=1 or s.st_size>16*1024*1024:
        os.close(fd);fail('unsafe_storage_registry')
    return fd

def identifier(value):
    try:return str(uuid.UUID(value))
    except(ValueError,TypeError,AttributeError):fail('invalid_storage_reservation')

def volume_uuid_for_fd(fd):
    """Darwin volume identity from the opened directory, not a mount-path lookup.

    st_dev is assigned again on remount. ATTR_VOL_UUID is the persistent volume
    identity also used by Core's volumeUUIDStringKey. An unavailable UUID never
    authorizes fallback to a matching transient device number.
    """
    if sys.platform!='darwin':return None
    import ctypes
    class Attributes(ctypes.Structure):
        _fields_=[('bitmapcount',ctypes.c_uint16),('reserved',ctypes.c_uint16),('commonattr',ctypes.c_uint32),('volattr',ctypes.c_uint32),('dirattr',ctypes.c_uint32),('fileattr',ctypes.c_uint32),('forkattr',ctypes.c_uint32)]
    attributes=Attributes(bitmapcount=5,volattr=0x80000000|0x00040000)
    result=ctypes.create_string_buffer(20)
    query=ctypes.CDLL(None,use_errno=True).fgetattrlist
    query.argtypes=[ctypes.c_int,ctypes.POINTER(Attributes),ctypes.c_void_p,ctypes.c_size_t,ctypes.c_ulong];query.restype=ctypes.c_int
    if query(fd,ctypes.byref(attributes),result,len(result),0)!=0 or int.from_bytes(result.raw[:4],sys.byteorder)!=20:return None
    return str(uuid.UUID(bytes=result.raw[4:20]))

def library_identity_matches(library,fd):
    info=os.fstat(fd)
    if info.st_ino!=library.get('rootFileID'):return False
    registered=library.get('volumeUUID')
    if registered is None:return info.st_dev==library.get('deviceID')
    try:return uuid.UUID(registered)==uuid.UUID(volume_uuid_for_fd(fd))
    except(ValueError,TypeError,AttributeError,OSError):return False

def same_registered_volume(first,second):
    a,b=first.get('volumeUUID'),second.get('volumeUUID')
    if a is not None and b is not None:
        try:return uuid.UUID(a)==uuid.UUID(b)
        except(ValueError,TypeError,AttributeError):fail('unsafe_storage_registry',field='volume identity')
    return first.get('deviceID')==second.get('deviceID')

def preflight(value):
    """Check the locked Core reservation and real available blocks before spawn.

    Read-only: never releases/shrinks a reservation or creates a storage root.
    Admission cannot reserve unmodelled downloader staging/peak overhead.
    """
    options={'gameID':value['gameID'],'platform':value['platform'],'expectedInstallPlan':value.get('expectedInstallPlan'),'storageReservationID':value.get('storageReservationID')}
    store=value.get('store','steam')
    plan=normalize_epic(options) if store=='epic' else normalize(options)
    if plan is None and options['storageReservationID'] is None:return
    target=pathlib.Path(value['installDir']);target_fd=canonical_directory(target,field="installDir")
    try:
        fs=os.fstatvfs(target_fd);free=fs.f_bavail*fs.f_frsize
        if options['storageReservationID']is None:
            if plan['installedBytes']>free:fail('disk_full')
            return
        with contextlib.ExitStack()as stack:
            directory=canonical_directory(state_root()/'Storage',field='storage directory');stack.callback(os.close,directory)
            d=os.fstat(directory)
            if d.st_uid!=os.getuid()or stat.S_IMODE(d.st_mode)!=0o700:fail('unsafe_storage_registry')
            lock=private_file(directory,'registry.lock');stack.callback(os.close,lock);fcntl.flock(lock,fcntl.LOCK_SH);stack.callback(fcntl.flock,lock,fcntl.LOCK_UN)
            fd=private_file(directory,'libraries.json')
            with os.fdopen(fd,'rb')as stream:registry=json.load(stream)
            if registry.get('schema')!=1 or registry.get('kind')!='ready-game-storage-v1':fail('invalid_storage_reservation')
            libraries=registry.get('libraries');installs=registry.get('installations');reservations=registry.get('reservations')
            if not isinstance(libraries,list)or len(libraries)>1000 or not isinstance(installs,list)or len(installs)>100000 or not isinstance(reservations,list)or len(reservations)>10000:fail('invalid_storage_reservation')
            own=[x for x in reservations if identifier(x.get('id'))==identifier(options['storageReservationID'])]
            if len(own)!=1:fail('invalid_storage_reservation',field='reservation missing or duplicate')
            own=own[0];library=next((x for x in libraries if identifier(x.get('id'))==identifier(own.get('libraryID'))),None)
            install=next((x for x in installs if identifier(x.get('id'))==identifier(own.get('installationID'))),None)
            if library is None or install is None or library.get('isRemoved')is not False or identifier(install.get('libraryID'))!=identifier(library['id'])or install.get('store')!=store or install.get('gameID')!=value['gameID']or install.get('platform')!=value['platform']or identifier(own.get('ownerProfileID'))!=identifier(value['profileID'])or(value.get('jobID')is not None and own.get('jobID')not in(None,value['jobID'])):fail('invalid_storage_reservation',field='registry binding')
            relative=install.get('relativePath')
            if not isinstance(relative,str)or any(x in('','.','..')for x in relative.split('/'))or relative.startswith('/'):fail('invalid_storage_reservation')
            root=pathlib.Path(library['rootPath']);root_fd=canonical_directory(root,field="library directory");stack.callback(os.close,root_fd);s=os.fstat(root_fd)
            expected_fd=managed_directory(root_fd,relative);stack.callback(os.close,expected_fd)
            expected=os.fstat(expected_fd);actual=os.fstat(target_fd)
            if not library_identity_matches(library,root_fd)or(actual.st_dev,actual.st_ino)!=(expected.st_dev,expected.st_ino)or actual.st_dev!=s.st_dev:fail('unsafe_installation',field='target/library identity')
            requested=uint(own.get('requestedBytes'));remaining=uint(own.get('remainingBytes'))
            required=plan['installedBytes'] if plan else requested
            if requested<required or remaining>requested:fail('invalid_storage_reservation')
            done=value.get('bytesCompleted');done=done if type(done)is int and value.get('bytesTotal')==required and 0<=done<=required else 0
            needed=max(remaining,required-done);other=0
            for item in reservations:
                if identifier(item['id'])==identifier(own['id']):continue
                l=next((x for x in libraries if identifier(x.get('id'))==identifier(item.get('libraryID'))),None)
                if l is None:fail('invalid_storage_reservation')
                if same_registered_volume(library,l):
                    other+=uint(item.get('remainingBytes'))
                    if other>U64:fail('invalid_storage_reservation')
            if other>free or needed>free-other:fail('disk_full')
    except BridgeError:raise
    except(OSError,ValueError,TypeError,KeyError,AttributeError,OverflowError):fail('invalid_storage_reservation',field='registry data')
    finally:os.close(target_fd)
