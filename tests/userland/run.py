#!/usr/bin/env python3
"""Real U-mode network contracts against the fixed Linux reference."""
import sys
from pathlib import Path
sys.path[:0] = [str(Path(__file__).resolve().parent), str(Path(__file__).resolve().parents[1])]
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import time

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'tests/diff-abi'))
import harness
from arch_profiles import PROFILES
from sdcard import preliminary_image

def ipv4_basic_output(raw,cpus=1):
    records = [line for line in raw.replace('\r', '').splitlines() if line.startswith(('IPV4 CASE ', 'NETWORK PASS ipv4_basic'))]
    expected = ['IPV4 CASE ' + name + ' PASS' for name in (
        'raw-two-receivers-peek-trunc', 'raw-large-loopback', 'broadcast-permission-receive')]
    return (records == expected + ['NETWORK PASS ipv4_basic'] and 'IPV4 FAIL' not in raw and
        re.findall(r'^IPV4 CALLER cpu=(\d+) cpus=(\d+)$', raw.replace('\r', ''), re.M) ==
        [('1' if cpus>1 else '0',str(cpus))])

def ipv4_reference_fixture(image,directory):
    marker=directory/'reference-network-setup';marker.touch()
    harness.run_logged(['debugfs','-w','-R',f'write "{marker}" /reference-network-setup',str(image)],
                       directory/'reference-setup.log')

def workload_source(name):
    if name == 'cgroup': return ROOT / 'tests/workloads/resource/cgroup.c'
    if name == 'core_dump': return ROOT / 'tests/workloads/resource/core_dump.c'
    if name == 'exec_capacity': return ROOT / 'tests/workloads/resource/exec_capacity.c'
    if name == 'mount_namespace': return ROOT / 'tests/workloads/resource/mount_namespace.c'
    if name == 'bpf_abi': return ROOT / 'tests/workloads/resource/bpf_abi.c'
    if name == 'vdso_time': return ROOT / 'tests/workloads/resource/vdso_time.c'
    return ROOT / ({'futex_vector':'tests/workloads/futex/vector.c','pi':'tests/workloads/futex/pi.c','mount_bind':'tests/workloads/resource/mount_bind.c','mount_move':'tests/workloads/resource/mount_move.c','execveat':'tests/workloads/resource/execveat.c','chroot':'tests/workloads/resource/chroot.c','proc_thread_resources':'tests/workloads/resource/proc_thread_resources.c','clone_resources':'tests/workloads/resource/clone_resources.c','remount':'tests/workloads/resource/remount.c','mount_attributes':'tests/workloads/resource/mount_attributes.c','shm_query':'tests/workloads/resource/shm_query.c','shm_lock':'tests/workloads/resource/shm_lock.c','madvise':'tests/workloads/resource/madvise.c','acl':'tests/workloads/resource/acl.c','vdso_dontneed':'tests/workloads/resource/vdso_dontneed.c','kcmp':'tests/workloads/resource/kcmp.c','ioprio':'tests/workloads/resource/ioprio.c','memlock':'tests/workloads/resource/memlock.c','pidfd':'tests/workloads/resource/pidfd.c','nproc':'tests/workloads/resource/nproc.c','rt':'tests/workloads/resource/rt.c','cpu':'tests/workloads/resource/cpu.c','ipc_proc':'tests/workloads/ipc/proc_sysvipc.c','memory':'tests/workloads/resource/memory.c','mremap':'tests/workloads/mremap/caller.c','futex':'tests/workloads/futex/caller.c','posix':'tests/workloads/signal/posix.c','queued':'tests/workloads/signal/queued.c','altstack':'tests/workloads/signal/altstack.c','event':'tests/workloads/event/caller.c','pipe':'tests/workloads/pipe/caller.c','epoll':'tests/workloads/epoll/delivery.c'}.get(name,f'tests/workloads/network/{name}.c'))

def cgroup_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('CGROUP ')]
    return lines==['CGROUP CASE '+name+' PASS' for name in ('hierarchy','atomic-clone-exit','fd-and-rollback','group-migration-inheritance','delegation-opener')]+['CGROUP END 5']


def core_dump_output(raw):
    cases = ('image', 'limit', 'dumpable', 'symlink', 'hardlink', 'replace',
             'threads-blocked-running-nonleader-failure', 'fsize', 'unsafe-mode',
             'bounded-prefix', 'filter-categories-headers-cow-discard-vdso',
             'filter-private-shared-hugetlb', 'cold-anonymous-low-limit-later-payload')
    lines = [line for line in raw.splitlines()
             if line.startswith(('CORE CASE ', 'CORE END ', 'CORE coredump_filter '))]
    return lines == ['CORE coredump_filter proc PASS',
                     *(f'CORE CASE {case} PASS' for case in cases), 'CORE END 14']


def core_dump_extract(image,folder):
    for name,expected in (('core',1),('core-threads',2)):
        core=folder/(name+'.elf')
        subprocess.run(['debugfs','-R',f'dump /core-test/{name} {core}',str(image)],
                       stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)
        logpath=folder/(name+'-readelf.log')
        with logpath.open('w') as log:
            subprocess.run(['readelf','-h','-l','-n',str(core)],stdout=log,stderr=subprocess.STDOUT,check=True)
        if logpath.read_text().count('NT_PRSTATUS')!=expected:
            raise RuntimeError(f'{name} lacks {expected} native PRSTATUS notes')

def sendfile_tcp_output(raw,performance):
    lines=raw.replace('\r','').splitlines()
    resources=re.findall(r'^SENDFILE-TCP RESOURCE fd_before=(\d+) fd_after=(\d+)$',raw.replace('\r',''),re.M)
    if len(resources)!=1 or resources[0][0]!=resources[0][1]:return False
    if lines.count('NETWORK PASS sendfile_tcp')!=1:return False
    if performance:
        metrics=re.findall(r'^SENDFILE-TCP PERF chunk=(\d+) bytes=(\d+) accepted_ns=(\d+) complete_ns=(\d+) sender_cpu_ns=(\d+) sender_cpu=(\d+) receiver_cpu=(\d+)$',raw.replace('\r',''),re.M)
        return (len(metrics)==2 and all(int(row[0])==chunk and int(row[1])==8388608 and
            0<int(row[2])<=int(row[3]) and int(row[4])>0 for row,chunk in zip(metrics,(4096,262144))))
    cases=[line for line in lines if line.startswith('SENDFILE-TCP CASE ')]
    return cases==[f'SENDFILE-TCP CASE {name} PASS' for name in (
        'content-offset-eof','nonblocking-short-resume','signal-before-progress',
        'signal-after-prefix','reset-after-prefix','cancel-last-sender','shutdown-no-progress','sparse-memory-source',
        'concurrent-send-write','cancel-shared-sender','pipe-to-tcp-splice')]


def sendfile_tcp_fixture(image,directory):
    data=directory/'sendfile-tcp-data'
    # Fixed bytes, generated outside the measured program and identical in
    # every kernel's cloned image. The reader validates every received byte.
    block=bytes(range(251))*4096
    with data.open('wb') as stream:
        left=8*1024*1024
        while left:
            size=min(left,len(block));stream.write(block[:size]);left-=size
    batch=directory/'sendfile-tcp-data.debugfs'
    batch.write_text(f'write "{data.resolve()}" /sendfile-tcp-data\n')
    harness.run_logged(['debugfs','-w','-f',str(batch),str(image)],directory/'sendfile-tcp-data-install.log')


def futex_lines(raw,cpus):
    names=['abi','atomics']+[f'compare-{cmp}-old-{value}' for cmp in range(6) for value in (-1,0,1)]+['requeue-near','requeue-offset','wake-zero','wake-negative','wake-both','shared','robust']
    expected=[f'FUTEX CALLER CPUS {cpus}',*[f'FUTEX CASE {name} PASS' for name in names],*[f'FUTEX CPU {cpu} PASS' for cpu in range(cpus)],'FUTEX CASE caller-cpus PASS','FUTEX CALLER PASS cases=28']
    lines=[line[line.index('FUTEX '):] for line in raw.replace('\r','').splitlines() if any(token in line for token in ('FUTEX CALLER ','FUTEX CASE ','FUTEX CPU '))]
    return lines,expected

def mremap_output(raw,cpus):
    lines=raw.replace('\r','').splitlines()
    actual=[line for line in lines if line.startswith(('MREMAP CASE ','MREMAP END '))]
    expected=[f'MREMAP CASE {name} PASS' for name in ('realloc','remote-move-reuse','shared-file-msync-truncate','sysv-shrink-ownership','duplicate-and-dontunmap','sparse-detach-boundary')]+['MREMAP END 6']
    remote=re.findall(r'^MREMAP CPU remote index=(\d+) affinity=(\d+) role=(?:mover|reader) content=PASS$',raw.replace('\r',''),re.M)
    return (actual==expected and [(int(i),int(a)) for i,a in remote]==[(i,i) for i in range(cpus)] and
            len([line for line in lines if line.startswith(f'MREMAP BEGIN cpus={cpus} ')])==1 and
            len([line for line in lines if line.startswith('MREMAP METRIC realloc ')])==1 and
            not any(line.startswith('MREMAP FAIL') for line in lines))


def clone_resources_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('CLONE-RES ')]
    return lines==['CLONE-RES CASE thread-files-fs PASS','CLONE-RES CASE process-vm-files-exec PASS','CLONE-RES CASE clear-sighand PASS','CLONE-RES exact-tid OK','CLONE-RES CASE clone3 PASS','CLONE-RES CASE pidfd PASS','CLONE-RES END 5']


def proc_thread_resources_output(raw):
    lines=raw.replace('\r','').splitlines()
    return all(lines.count(marker)==1 for marker in (
        'PASS proc-thread resources and directory enumeration',
        'PASS proc-thread old directory after exit'))


def chroot_fixture(image, directory, arch):
    """Use the fixed release BusyBox and its real musl loader in this fixture."""
    cached=ROOT/'build/exec-root-20261031'/('busybox-'+arch)
    cached.mkdir(parents=True,exist_ok=True)
    busybox=cached/'busybox'
    if not busybox.exists():
        subprocess.run(['debugfs','-R',f'dump /musl/busybox {busybox}',str(preliminary_image(arch))],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)
    headers=subprocess.check_output(['readelf','-lW',str(busybox)],text=True)
    interpreter=re.findall(r'Requesting program interpreter: ([^\]]+)',headers)
    commands=[f'write "{busybox}" /busybox','set_inode_field /busybox mode 0100755']
    if interpreter:
        loader=cached/'libc.so'
        if not loader.exists():
            subprocess.run(['debugfs','-R',f'dump /musl/lib/libc.so {loader}',str(preliminary_image(arch))],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)
        assert len(interpreter)==1 and interpreter[0].startswith('/lib/')
        commands+=['mkdir /lib',f'write "{loader}" {interpreter[0]}',f'set_inode_field {interpreter[0]} mode 0100755',f'write "{loader}" /lib/libc.so','set_inode_field /lib/libc.so mode 0100755']
    batch=directory/'chroot-payload.debugfs';batch.write_text('\n'.join(commands)+'\n')
    with (directory/'chroot-payload.log').open('w') as log:subprocess.run(['debugfs','-w','-f',str(batch),str(image)],stdout=log,stderr=subprocess.STDOUT,check=True)
    (directory/'chroot-payload.json').write_text(json.dumps({'busybox_sha256':digest(busybox),'loader':interpreter},indent=2)+'\n')


def unix_named_output(raw,performance):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('UNIX-NAMED ')]
    if not performance:
        names=('stream-names-accept4-shutdown','inode-rename-hardlink-unlink','dgram-reconnect-unspec-source-autobind','credentials-snapshots-dac','fault-no-sideeffects','queue-space-poll-epoll-backlog','many-senders-source-order')
        return lines==[*(f'UNIX-NAMED CASE {name} PASS' for name in names),'UNIX-NAMED END 7']
    metrics=re.findall(r'^UNIX-NAMED PERF name=(\S+) bytes=(\d+) count=(\d+) wall_ns=(\d+) bytes_per_sec=(\d+) ops_per_sec=(\d+) p50_ns=(\d+) p95_ns=(\d+) max_ns=(\d+) thread_cpu_ns=(\d+) rss_kib=(\d+)$',raw.replace('\r',''),re.M)
    expected=[('pathname-stream-four',16777216,256),('abstract-dgram-four',524288,4096),('pathname-stream-connections',0,1024)]
    return len(lines)==4 and lines[-1]=='UNIX-NAMED PERF END 3' and len(metrics)==3 and all(
        (row[0],int(row[1]),int(row[2]))==want and int(row[3])>0 and int(row[5])>0 and
        0<int(row[6])<=int(row[7])<=int(row[8]) and int(row[9])>0 and int(row[10])>=0
        for row,want in zip(metrics,expected))


def unix_control_output(raw,performance,cpus):
    lines=[line for line in raw.replace('\r','').splitlines() if 'UNIX-CONTROL ' in line]
    if not lines or any(not line.startswith('UNIX-CONTROL ') for line in lines):return False
    resource=re.fullmatch(r'UNIX-CONTROL RESOURCE fd_before=(\d+) fd_after=(\d+)',lines[-1])
    if not resource or resource[1]!=resource[2]:return False
    if not performance:
        names=('rights-file-pipe-socket-eventfd-opath-shared-state-cloexec',
            'send-retains-file-after-close-and-fd-reuse','control-none-small-multiple-records-truncation',
            'credentials-partial-control-and-rights-truncation','bad-fd-and-253-254-rights-limit',
            'receive-full-fd-table-payload-and-partial-rights',
            'inflight-nofile-eight-ninth-allowed-tenth-rejected-drain-uid-account',
            'exit-group-blocked-sendmsg-releases-unpublished-rights','peek-duplicates-and-plain-read-discards-rights',
            'stream-rights-and-credential-boundaries','stream-zero-peek-read-fault-null-cookie-old-packet',
            'empty-datagram-delivers-rights-and-credentials',
            'credentials-real-ids-peer-snapshot-explicit-permissions','passcred-option-autobind-listener-inheritance',
            'fault-send-control-no-enqueue','libc-sendmsg-control-fault-observation',
            'null-control-nonzero-capacity-discards-rights','null-name-skips-readonly-namelen-output',
            'fault-receive-control-returns-payload-ctrunc',
            'fault-partial-control-installs-first-fd','fault-dgram-payload-consumes-and-drops-rights',
            'malformed-and-empty-rights-control','concurrent-transfer-source-close-with-cycle-churn')
        libc=[line for line in lines if line.startswith('UNIX-CONTROL ACTION libc-sendmsg-inaccessible-control ')]
        if len(libc)!=1 or libc[0] not in ('UNIX-CONTROL ACTION libc-sendmsg-inaccessible-control outcome=sigsegv',
            'UNIX-CONTROL ACTION libc-sendmsg-inaccessible-control outcome=efault'):return False
        actions={
            'inflight-nofile-eight-ninth-allowed-tenth-rejected-drain-uid-account':'UNIX-CONTROL ACTION inflight-quota-numeric-uid-rotation executed=1',
            'exit-group-blocked-sendmsg-releases-unpublished-rights':'UNIX-CONTROL ACTION exit-group-pending-control sleeping_sender=1 original_pipe_writer_closed=1 eof_after_wait=1',
            'stream-zero-peek-read-fault-null-cookie-old-packet':'UNIX-CONTROL ACTION stream-null-cookie pid=0 uid=0 gid=0',
            'credentials-real-ids-peer-snapshot-explicit-permissions':'UNIX-CONTROL ACTION credentials-distinct-real-effective-ids executed=1',
            'libc-sendmsg-control-fault-observation':libc[0]}
        expected=[]
        for name in names:
            if name in actions:expected.append(actions[name])
            expected.append(f'UNIX-CONTROL CASE {name} PASS')
        expected += ['UNIX-CONTROL ACTION gc-concurrent-churn queues=32 closed_user_fds=64',
            'UNIX-CONTROL ACTION gc-self-cycle queues=32 closed_user_fds=64',
            'UNIX-CONTROL ACTION gc-mutual-cycle queues=64 closed_user_fds=128',
            'UNIX-CONTROL ACTION gc-external-root retained_message_read=1 closed_user_fds=4',
            'UNIX-CONTROL ACTION gc-unaccepted-child queued_children=16 closed_user_fds=32',
            'UNIX-CONTROL END 23']
        return lines[:-1]==expected
    metrics=[re.fullmatch(r'UNIX-CONTROL PERF name=(stream|dgram)-(none|passcred|rights) type=(stream|dgram) mode=(none|passcred|rights) pairs=4 rounds_per_pair=1024 count=4096 bytes=524288 cpus=(1|2|4) wall_ns=(\d+) thread_cpu_ns=(\d+) p50_ns=(\d+) p95_ns=(\d+) max_ns=(\d+) ops_per_sec=(\d+)',line) for line in lines[:-2]]
    expected=[(kind,mode) for kind in ('stream','dgram') for mode in ('none','passcred','rights')]
    return (len(lines)==8 and lines[-2]=='UNIX-CONTROL PERF END 6' and len(metrics)==6 and
        all(row and (row[1],row[2])==want and (row[3],row[4])==want and int(row[5])==cpus and
            int(row[6])>0 and int(row[7])>0 and 0<int(row[8])<=int(row[9])<=int(row[10]) and int(row[11])>0
            for row,want in zip(metrics,expected)))


def unix_seqpacket_owners(raw,arch):
    if not PROFILES[arch].root_success(raw,0):return False
    if arch=='loongarch':return 'LA root owners released; pages=' in raw and ' heap-live=0' in raw
    stacks=re.findall(r'BoarOS: task stacks released=(0x[0-9a-f]+) min-free=(0x[0-9a-f]+) max-used=(0x[0-9a-f]+)',raw)
    return len(stacks)==1 and int(stacks[0][0],16)>0 and int(stacks[0][1],16)>=1024 and int(stacks[0][2],16)>0


def unix_seqpacket_output(raw,performance,cpus):
    lines=[line for line in raw.replace('\r','').splitlines() if any(prefix in line for prefix in ('UNIXSEQ ','UNIX-CONTROL '))]
    if not lines or any(not line.startswith(('UNIXSEQ ','UNIX-CONTROL ')) for line in lines):return False
    resource=re.fullmatch(r'UNIXSEQ RESOURCE fd_before=(\d+) fd_after=(\d+)',lines[-1])
    if not resource or resource[1]!=resource[2]:return False
    if performance:
        metrics=[re.fullmatch(r'UNIXSEQ PERF name=seqpacket-(none|passcred|rights) type=seqpacket mode=(none|passcred|rights) pairs=4 rounds_per_pair=1024 count=4096 bytes=524288 cpus=(1|2|4) wall_ns=(\d+) thread_cpu_ns=(\d+) p50_ns=(\d+) p95_ns=(\d+) max_ns=(\d+) ops_per_sec=(\d+)',line) for line in lines[:-2]]
        return (len(lines)==5 and lines[-2]=='UNIXSEQ PERF END 3' and len(metrics)==3 and
            all(row and row[1]==row[2]==mode and int(row[3])==cpus and int(row[4])>0 and int(row[5])>0 and
                0<int(row[6])<=int(row[7])<=int(row[8]) and int(row[9])>0
                for row,mode in zip(metrics,('none','passcred','rights'))))
    focus=('socketpair-type-flags-path-abstract-autobind-peercred',
        'unconnected-listener-flags-more-eor-waitall-sendto',
        'record-peek-trunc-empty-zero-read-recv-eof-controls',
        'vectored-content-fault-atomic-send-consumed-receive-size-limit',
        'raw-header-iov-control-import-before-state-reset-and-fd-interpretation',
        'final-msghdr-fault-payload-consumed-installed-right-survives',
        'source-current-name-after-send-latebind-and-sender-close',
        'shutdown-drain-halfclose-reset-empty-child-no-sigpipe',
        'nonblock-backlog-accept-invalid-flags-address-fault-consumes-child',
        'poll-epoll-level-edge-oneshot-blocked-wake-eof')
    expected=[]
    for name in focus:
        if name=='shutdown-drain-halfclose-reset-empty-child-no-sigpipe':expected.append('UNIXSEQ ACTION sigpipe send=0 write=0 sendfile=0 total=0')
        if name=='poll-epoll-level-edge-oneshot-blocked-wake-eof':expected += [f'UNIXSEQ CPU index={cpu} affinity={cpu} rights=1 PASS' for cpu in range(cpus)]
        expected.append(f'UNIXSEQ CASE {name} PASS')
    control=('rights-file-pipe-socket-eventfd-opath-shared-state-cloexec',
        'send-retains-file-after-close-and-fd-reuse','control-none-small-multiple-records-truncation',
        'credentials-partial-control-and-rights-truncation','bad-fd-and-253-254-rights-limit',
        'receive-full-fd-table-payload-and-partial-rights',
        'inflight-nofile-eight-ninth-allowed-tenth-rejected-drain-uid-account',
        'exit-group-blocked-sendmsg-releases-unpublished-rights','peek-duplicates-and-plain-read-discards-rights',
        'credentials-real-ids-peer-snapshot-explicit-permissions','fault-send-control-no-enqueue',
        'libc-sendmsg-control-fault-observation','null-control-nonzero-capacity-discards-rights',
        'null-name-skips-readonly-namelen-output','fault-receive-control-returns-payload-ctrunc',
        'fault-partial-control-installs-first-fd','fault-dgram-payload-consumes-and-drops-rights',
        'malformed-and-empty-rights-control','concurrent-transfer-source-close-with-cycle-churn')
    libc=[line for line in lines if line.startswith('UNIX-CONTROL ACTION libc-sendmsg-inaccessible-control ')]
    if len(libc)!=1 or libc[0] not in ('UNIX-CONTROL ACTION libc-sendmsg-inaccessible-control outcome=sigsegv',
        'UNIX-CONTROL ACTION libc-sendmsg-inaccessible-control outcome=efault'):return False
    actions={
        'inflight-nofile-eight-ninth-allowed-tenth-rejected-drain-uid-account':'UNIX-CONTROL ACTION inflight-quota-numeric-uid-rotation executed=1',
        'exit-group-blocked-sendmsg-releases-unpublished-rights':'UNIX-CONTROL ACTION exit-group-pending-control sleeping_sender=1 original_pipe_writer_closed=1 eof_after_wait=1',
        'credentials-real-ids-peer-snapshot-explicit-permissions':'UNIX-CONTROL ACTION credentials-distinct-real-effective-ids executed=1',
        'libc-sendmsg-control-fault-observation':libc[0]}
    for name in control:
        if name in actions:expected.append(actions[name])
        expected.append(f'UNIX-CONTROL CASE {name} PASS')
    expected += ['UNIX-CONTROL ACTION gc-concurrent-churn queues=32 closed_user_fds=64',
        'UNIX-CONTROL ACTION gc-self-cycle queues=32 closed_user_fds=64',
        'UNIX-CONTROL ACTION gc-mutual-cycle queues=64 closed_user_fds=128',
        'UNIX-CONTROL ACTION gc-external-root retained_message_read=1 closed_user_fds=4',
        'UNIX-CONTROL ACTION gc-unaccepted-child queued_children=16 closed_user_fds=32',
        'UNIXSEQ END focus=10 control=19']
    return lines[:-1]==expected


# Exact, ordered protocol: 30 semaphore cases, 4 independent socketpair cases,
# one real affinity/commit/wait/undo row per CPU, and unchanged FD/IPC counts.
SEM_CASES=('native64-libc-raw','private-key-create-exclusive','stat-set-info-index',
    'values-all-pid-times','atomic-duplicate-indices','atomic-rollback-nowait',
    'operation-index-value-ranges','wait-zero-count-wake','wait-negative-count-wake',
    'timeout-validation-no-mutation','signal-eintr-waiter-removed','remove-wakes-both-waiters',
    'numeric-ids-permissions','fault-import-no-sideeffects','undo-normal-exit',
    'undo-fork-no-inheritance','undo-pthread-share-before-first','undo-clone-share-before-first',
    'undo-last-shared-exit','undo-exec-preserve','undo-nonleader-exec-preserve',
    'undo-setval-clears-one','undo-setall-clears-all','undo-exit-clamps-bounds',
    'undo-adjustment-range-rollback','clone-invalid-flags-owner-retained',
    'published-limits-large-user-import','remove-discards-stale-undo',
    'zero-operation-read-permission','actual-caller-cpus')

def sysv_sem_output(raw,cpus):
    lines=[line for line in raw.replace('\r','').splitlines() if 'SYSV-SEM ' in line or 'SOCKETPAIR ' in line]
    expected=[f'SYSV-SEM BEGIN cpus={cpus}']
    for name in SEM_CASES:
        if name=='actual-caller-cpus':expected += [f'SYSV-SEM CPU index={cpu} affinity={cpu} commit=1 wait=1 undo=1 PASS' for cpu in range(cpus)]
        expected.append(f'SYSV-SEM CASE {name} PASS')
    expected += ['SYSV-SEM END 30',*(f'SOCKETPAIR CASE {name} PASS' for name in (
        'creation-errors-output-prefix','fault-before-create-no-installed-fd',
        'flags-and-live-unix-content','fd-reservation-before-family')),'SOCKETPAIR END 4']
    if len(lines)!=len(expected)+1 or lines[:-1]!=expected:return False
    resource=re.fullmatch(r'SYSV-SEM RESOURCE fd_before=(\d+) fd_after=(\d+) sets_before=(\d+) sets_after=(\d+) members_before=(\d+) members_after=(\d+)',lines[-1])
    return bool(resource and all(resource[i]==resource[i+1] for i in (1,3,5)))


MSG_CASES=('native64-libc-raw','key-generation-exclusive','fifo-equal-except-negative-long-min',
    'e2big-preserves-noerror-consumes','byte-and-zero-message-count-capacity',
    'stat-info-index-native-command','copy-ordinal-errors-and-no-mutation',
    'send-import-copy-prepare-receive-consumed-fault','numeric-uid-permissions-and-stat-any','fork-blocking-bidirectional-content',
    'signal-no-restart','actual-caller-cpus')
def sysv_msg_output(raw,cpus):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('SYSV-MSG ')]
    expected=['SYSV-MSG BEGIN']
    for name in MSG_CASES:
        if name=='actual-caller-cpus':expected += [f'SYSV-MSG CPU index={cpu} affinity={cpu} send=1 receive=1 PASS' for cpu in range(cpus)]
        expected.append(f'SYSV-MSG CASE {name} PASS')
    return lines==expected+['SYSV-MSG RESOURCE queues=0 messages=0 bytes=0','SYSV-MSG END 12']

CPU_CASES=('getcpu-prefix-local','limit-default-set-fork','limit-soft-signal-and-update',
    'limit-hard-kill','cpu-sleep-abi','cpu-sleep-process-and-other-thread','limit-thread-and-exec','cpu-sleep-interrupt-and-output-fault','cpu-sleep-target-exit-and-caller-kill','absolute-sleep-stop-reloads-request')
def cpu_output(raw,cpus):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('CPU ')]
    expected=['CPU BEGIN',*[f'CPU EXEC index={i} PASS' for i in range(cpus)],
        *(f'CPU CASE {name} PASS' for name in CPU_CASES),'CPU END cases=10']
    return lines==expected

MEMORY_CASES=('as-map','as-fixed','data-private','data-zero','data-fixed','protect-prefix',
    'protect-hole','remap-growth','remap-fixed','brk-same-page','shm-as','stack-initial',
    'stack-as','stack-soft','stack-large','stack-guard','file-shm-data','caller-limits','shared-admission','limit-abi','limit-thread-fork',
    'limit-exec','limit-nonleader-exec')
def memory_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('MEMORY ')]
    cases=[re.fullmatch(r'MEMORY CASE (\S+) PASS checks=([1-9][0-9]*)',line) for line in lines[:-1]]
    return (len(cases)==len(MEMORY_CASES) and all(cases) and
        tuple(case[1] for case in cases)==MEMORY_CASES and lines[-1]=='MEMORY END cases=23 failures=0')

def digest(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream,'sha256').hexdigest()

def nproc_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('NPROC ')]
    names=('quota','root-exempt','capability-exempt','zombie','threads','deferred-exec','transfer-boundary','nonleader-exec')
    return lines==[*(f'NPROC CASE {name} PASS status=0' for name in names),'NPROC END cases=8 failures=0']

MEMLOCK_CASES=('onfault-residency-and-unlock','overlap-rounding-protect','execute-only-population','abi-errors-and-hole-prefix',
    'all-future-current-map-locked','numeric-user-limit-and-fixed-preservation','fork-remap-unmap-accounting',
    'mincore-cache-hole-fault-and-disclosure','shared-mm-lock-unmap-query',
    'file-lock-truncate-private-cow','exec-clears-lock-state')
def memlock_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('MEMLOCK ')]
    return lines==[*(f'MEMLOCK CASE {name} PASS' for name in MEMLOCK_CASES),'MEMLOCK END 11']

def futex_vector_output(raw):
    lines=[line for line in raw.splitlines() if line.startswith('FUTEX-VECTOR')]
    return lines==[*(f'FUTEX-VECTOR CASE {name} PASS' for name in ('abi-deadline-precedence','duplicates-requeue-caller-cpus','shared-fork-forced-exit','signal-and-restart','pi-requeue-abi','pi-proxy-broadcast-priority-shared','pi-mismatched-wake-requeue','pi-phase-signal-timeout','pi-access-fault-owner-waiter-exit','pi-error-completed-prefix','file-alias-unmap-unlink')),'FUTEX-VECTOR END 11']

def pi_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('PI ')]
    return lines==[*(f'PI CASE {name} PASS' for name in ('raw-owner-and-trylock','raw-clock-errors','contention-donation-revoke','timeout-and-noninterruptible-restart','shared-fork-handoff','libc-robust-recovery','queued-owner-exit','priority-inversion-scheduling','chain-donation-cycle','mixed-normal-pi-waiters','shared-alias-owner-fault','fixup-fault-retains-live-owner','killed-waiter-withdraws-donation','repriority-order-fork-base','caller-cpu-affinity')),'PI END 15']

REMOUNT_CASES=('attributes-readonly-busy-ofd-and-restored-write','shared-mapping-close-fork-and-final-owner','unlinked-read-owner-and-unmount','synchronous-superblock-flags-and-live-bind-views','root-dirty-sync-readonly-and-readwrite')
def remount_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('REMOUNT ')]
    return lines==[*(f'REMOUNT CASE {name} PASS' for name in REMOUNT_CASES),f'REMOUNT END {len(REMOUNT_CASES)}']

BIND_CASES=('expiry-marker-activity-busy-and-view-isolation',
    'directory-file-bind-and-unlinked-owner','alias-rename-held-dirfd-cwd-and-parent',
    'independent-readonly-nodev-noexec-nosuid','recursive-clone-and-lazy-child-owner',
    'source-target-type-and-nonmount-errors','original-unmount-keeps-bind-instance',
    'lazy-final-dirfd-mmap-remove-and-cow','devpts-ptmx-file-bind-peer-and-last-owner')
def mount_bind_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('BIND ')]
    return lines==[*(f'BIND CASE {name} PASS' for name in BIND_CASES),f'BIND END {len(BIND_CASES)}']

MOVE_CASES=('live-subtree-identity-attributes-fd-cwd-and-maps',
 'source-root-type-cycles-and-failure-rollback','stack-unstack-cross-parent-and-preserved-flags',
 'source-target-symlinks-and-file-mount','permission-before-source-validation',
 'nofollow-final-trailing-intermediate-and-int32','handshaken-move-detach-and-final-owners')
EXECVEAT_CASES=('absolute-dirfd-cwd-original-name','empty-readonly-opath-cloexec-elf',
 'renamed-unlinked-open-identity','nofollow-final-and-empty-symlink',
 'flags-path-fd-vector-error-order-rollback','dirfd-and-flags-int32-truncation',
 'script-fd-spelling-cloexec-and-interpreter','current-permission-noexec-writer-exclusion',
 'nonleader-exec-common-transaction','opened-file-authority-vs-current-execute-user',
 'setid-nnp-nosuid-and-unsafe-shared-fs','filecap-effective-nnp-and-nosuid')
def mount_move_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('MOVE ')]
    return lines==[*(f'MOVE CASE {name} PASS' for name in MOVE_CASES),'MOVE END 7']
def mount_namespace_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('MOUNTNS ')]
    return lines==[
        'MOUNTNS CASE unshare-cwd-isolation-proc-setns-last-owner PASS',
        'MOUNTNS CASE clone-flags-shared-fs-permissions PASS',
        'MOUNTNS END 2',
    ]
EXEC_CAPACITY_CASES=('large-argv-env','default-exact','default-over','stack-quarter-exact',
 'stack-quarter-over','floor-exact','floor-over','ceiling-exact','ceiling-over',
 'single-argv-exact','single-argv-over','single-env-exact','single-env-over',
 'many-empty-pointers','pointer-space-over','large-then-efault','execveat-large',
 'script-exact-original-pointers','script-over')

def exec_capacity_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('EXEC-CAP ')]
    return lines==[f'EXEC-CAP CASE {name} PASS' for name in EXEC_CAPACITY_CASES]+[f'EXEC-CAP END {len(EXEC_CAPACITY_CASES)}']


def execveat_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('EXECVEAT ')]
    return lines==[*(f'EXECVEAT CASE {name} PASS' for name in EXECVEAT_CASES),'EXECVEAT END cases=12 failures=0']

CHROOT_CASES=('pointer-path-type-and-capability-order','root-cwd-separation-and-unreachable',
 'absolute-relative-symlink-and-dotdot','held-outside-dirfd-and-fchdir',
 'fork-root-copy-and-inheritance','pthread-shared-root','clone-fs-shared-root',
 'renamed-root-identity','bind-root-mount-identity-and-parent','detached-root-last-owner',
 'failed-exec-preserves-root','execveat-held-outside-elf-and-rooted-interpreter',
 'busybox-chroot-exec-and-rooted-paths')
def chroot_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('CHROOT ')]
    return lines==[*(f'CHROOT CASE {name} PASS' for name in CHROOT_CASES),f'CHROOT END {len(CHROOT_CASES)}']

MOUNT_ATTR_CASES=('new-mount-flags-statfs-mounts','atime-tmpfs-views-and-directories','atime-ext4-views-and-directories','noatime-ofd-alias-flags-and-permission', 'nosymfollow-view-lookup-remount-recursive-and-fsmount', 'exec-script-format-writer-order', 'elf-interpreter-final-mount', 'symlinks-and-child-use-final-mount', 'access-directory-empty-fd-and-privilege', 'nodev-special-types-path-only-and-aliases', 'nodev-block-mount-source-and-type-order', 'mmap-noexec-mprotect-fork-remap-and-fixed-content', 'mmap-fd-rights-validation-and-no-mmap-order', 'overmount-proc-dirfd-and-prior-fd-rights', 'prior-pty-master-peer-path-and-io','mapping-owner-survives-close-and-fork-until-release')
def mount_attributes_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('MOUNT-ATTR ')]
    return lines==[*(f'MOUNT-ATTR CASE {name} PASS' for name in MOUNT_ATTR_CASES),f'MOUNT-ATTR END {len(MOUNT_ATTR_CASES)}']

SHM_QUERY_CASES=('namespace-limits-and-empty','allocated-pages-and-highest-index',
    'slot-descriptor-and-generation','permission-and-stat-any','resident-shared-pages',
    'rmid-attached-and-final-detach','holes-stale-ids-and-new-identity','error-order-and-user-copy')
def shm_query_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('SHM-QUERY ')]
    return lines==[*(f'SHM-QUERY CASE {name} PASS' for name in SHM_QUERY_CASES),'SHM-QUERY END 8']

SHM_LOCK_CASES=('mode-idempotence-and-lazy-pages','numeric-owner-zero-limit-before-repeat',
    'rounded-shared-uid-and-current-caller-limit','owner-creator-and-ipc-lock-capability',
    'real-uid-account-survives-uid-and-owner-change','rmid-fork-and-final-detach-return-quota',
    'mm-bytes-and-shm-uid-quota-are-independent','invalid-id-and-command-errors')
def shm_lock_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('SHM-LOCK ')]
    return lines==[*(f'SHM-LOCK CASE {name} PASS' for name in SHM_LOCK_CASES),'SHM-LOCK END 8']

MADVISE_CASES=('abi-width-alignment-zero-overflow',
    'populate-anonymous-permissions-holes-and-cow','populate-mmap-nonblock-file-eof-and-private-write',
    'dump-policy-partial-protect-fork-and-remap','populate-caller-cpus-shared-mm','free-private-content-write-and-cow',
    'free-types-lock-and-alignment','free-remote-writes','private-zero-rounding-protection',
    'private-cow-child-preserved','shared-anonymous-and-sysv-content','tmpfs-private-shared-data',
    'ext4-private-shared-data','locked-and-onfault-reject-after-prefix','hole-keeps-mapped-side-effects',
    'willneed-anonymous-and-file-types','remote-tlb-refault-shared-mm',
    'remove-shared-anonymous-and-sysv','remove-tmpfs-shared-file','remove-ext4-shared-file',
    'remove-hole-partial-and-private-anonymous-error',
    'dontfork-partial-dofork-cow','wipe-child-grandchild-and-keep','dontfork-shared-and-shm-attachment',
    'dontfork-tmpfs-private-owner','dontfork-ext4-private-owner','fork-policy-hole-prefix-and-remap',
    'wipe-pure-bss-zero-source','fork-remote-parent-cow-and-wipe')
def madvise_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('MADVISE ')]
    return lines==[*(f'MADVISE CASE {name} PASS' for name in MADVISE_CASES),'MADVISE END 29']

KCMP_CASES=('abi-lookup-type-fd-width','epoll-duplicate-watch-number','real-ofd-dup-offset-stable-order',
    'fork-empty-sighand-lazy-identity','vfork-shared-vm-independent-tables','clone-fs-shared-object',
    'pthread-shared-resources-tid-retirement','sysvsem-empty-shared-last-owner-undo',
    'both-target-realcreds-before-type-fd','nonleader-exec-identity-ofd-cloexec',
    'zombie-null-resources-reaped-esrch')
def ioprio_output(raw):
    return raw.replace('\r','').splitlines().count('IOPRIO PASS')==1 and 'IOPRIO FAIL' not in raw

def acl_output(raw):
    lines=raw.replace('\r','').splitlines()
    return lines.count('ACL CASE ext4 PASS')==1 and lines.count('ACL CASE tmpfs PASS')==1 and lines.count('ACL PASS')==1 and 'ACL FAIL' not in raw

def vdso_dontneed_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('VDSO ')]
    names=('discard-reload-sigreturn','fork-discard-reload',
           'concurrent-discard-reload','protection-discard-reload')
    return (len(lines)==6 and
        re.fullmatch(r'VDSO SOURCE (?:auxv|proc-maps-no-auxv) pages=[1-9][0-9]*',lines[0]) is not None and
        lines[1:]==[*(f'VDSO CASE {name} PASS' for name in names),'VDSO END 4'])

def kcmp_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('KCMP ')]
    return lines==[*(f'KCMP CASE {name} PASS' for name in KCMP_CASES),f'KCMP END {len(KCMP_CASES)}']

PIDFD_CASES=('abi-self-stat-fdinfo','getfd-shared-ofd-nonblock-wait-exit-reap',
    'open-zombie-and-retained-detached-identity','thread-target-and-last-thread-process-readiness',
    'queued-payload-and-scope-validation','realcreds-numeric-user-and-existing-fd-rights')
def pidfd_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('PIDFD ')]
    return lines==[*(f'PIDFD CASE {name} PASS' for name in PIDFD_CASES),'PIDFD END 6']

RT_CASES=('rt-default-set-fork','rtprio-unprivileged-limit-policy','rtprio-reset-on-fork',
    'rtprio-target-limit-and-owner','rttime-soft-signal-and-update','rttime-hard-kill',
    'rttime-yield-retains-budget','rttime-real-block-resets-budget','rttime-stop-continue-resets-budget')
def rt_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('RT ')]
    return lines==['RT BEGIN',*(f'RT CASE {name} PASS' for name in RT_CASES),'RT END cases=9']

IPC_PROC_CASES=('directory-and-real-descriptors','message-short-read-rewind',
    'unprivileged-global-metadata','removed-shm-attached-and-final-release','sem-and-msg-removal')
def ipc_proc_output(raw):
    lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('IPC-PROC ')]
    return lines==[*(f'IPC-PROC CASE {name} PASS' for name in IPC_PROC_CASES),'IPC-PROC END 5']

def run_loongarch(args):
    import tempfile
    from arch_profiles import PROFILES
    profile=PROFILES['loongarch']
    sys.path.insert(0,str(ROOT/'tests/loongarch'))
    from guest import run_guest
    from root import disk,execute
    from reference import archive
    work=args.output or Path(tempfile.mkdtemp(prefix='network-run.',dir=ROOT/'build/loongarch'))
    if args.output:work.mkdir(parents=True,exist_ok=False)
    program=work/'init'
    environment=os.environ.copy();environment['REALGCC']=str(ROOT/'build/loongarch/gcc-sf/root/bin/loongarch64-unknown-linux-gnusf-gcc')
    compiler=ROOT/('build/tools/loongarch/bin/loongarch64-unknown-linux-gnu-gcc' if args.libc=='glibc' else 'build/loongarch/musl-root/bin/musl-gcc')
    subprocess.run([str(compiler),*([] if args.libc=='glibc' else profile.raw_flags),*(['-DPIPE_SMOKE=1'] if args.workload=='pipe' else ['-DEVENT_SMOKE=1'] if args.workload=='event' else []),'-static','-O2','-pthread','-Wall','-Wextra','-Werror',
        '-Wl,-z,max-page-size=16384',str(workload_source(args.workload)),'-o',str(program)],env=environment,check=True)
    supervisor=work/'supervisor'
    execute([profile.compiler,*profile.raw_flags,'-O2','-DROOT_NETWORK_SETUP=1','-ffreestanding',
        '-fno-builtin','-fno-stack-protector','-nostdlib','-nostartfiles','-static','-no-pie',
        '-Wl,--build-id=none','-Wl,-z,max-page-size=16384','-T','tests/common/user.ld',
        'tests/loongarch/root_linux_init.c','tests/common/user_start.S','-o',supervisor])
    initrd=work/'initramfs.gz';initrd.write_bytes(archive([('dev',0o040755,b'',0,0),('dev/console',0o020600,b'',5,1),
        ('init',0o100755,supervisor.read_bytes(),0,0),('TRAILER!!!',0,b'',0,0)]))
    metadata={'arch':profile.name,'program_sha256':digest(program),'runs':{}}
    qemu=os.environ.get('QEMU_LOONGARCH64',profile.qemu)
    for platform in ('linux','boaros'):
        if args.only and args.only!=platform:continue
        for cpus in args.cpus or (1,):
            for memory in args.memory or ('512M','1G'):
                case=work/(f'{platform}-{memory}'+(f'-{cpus}cpu' if args.cpus else ''));case.mkdir()
                image=harness.fixture(case,program) if args.workload in ('ipv4_basic','pipe','event','altstack','queued','posix','futex','mremap','unix_control','unix_seqpacket','sysv_sem','sysv_msg','memory','cpu','ipc_proc','rt','nproc','pidfd','memlock','acl','vdso_dontneed','bpf_abi','vdso_time','kcmp','ioprio','madvise','shm_lock','shm_query','mount_attributes','remount','mount_bind','mount_move','mount_namespace','execveat','exec_capacity','core_dump','cgroup','chroot','proc_thread_resources','clone_resources','pi','futex_vector') else disk(case,program)
                if args.workload=='chroot':chroot_fixture(image,case,'loongarch')
                kernel=profile.linux_kernel() if platform=='linux' else args.kernel or ROOT/profile.kernel
                snapshot=case/'kernel';shutil.copyfile(kernel,snapshot)
                command=profile.boot(qemu,snapshot,memory)+['-drive',f'file={image},if=none,format=raw,id=root',
                    '-device',profile.block('modern'),'-net','none']
                command[command.index('-smp')+1]=str(cpus)
                if args.platform_config=='official':
                    command=command[:-2]+['-device','virtio-net-pci,netdev=net,addr=5,disable-legacy=on','-netdev','user,id=net','-rtc','base=utc']
                if platform=='linux':command+=['-initrd',str(initrd),'-append','console=ttyS0 rdinit=/init loglevel=3']
                try:code,raw=run_guest(command,120)
                except subprocess.TimeoutExpired as error:code=-1;raw=error.output
                (case/'console.log').write_text(raw)
                passed=not code and ('FUTEX CALLER PASS cases=28' if args.workload=='futex' else 'POSIX END failures=0' if args.workload=='posix' else 'QUEUED END failures=0' if args.workload=='queued' else 'ALTSTACK END 6' if args.workload=='altstack' else 'EPOLL PASS delivery' if args.workload=='epoll' else 'PIPE END 7' if args.workload=='pipe' else 'EVENT END 8' if args.workload=='event' else f'NETWORK PASS {args.workload}') in raw and 'fatal' not in raw and (
                    'Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if digest(program)!=metadata['program_sha256']:raise RuntimeError('ELF changed during comparison')
                if args.workload=='queued' and platform=='boaros':passed=passed and raw.count('QUEUED INIT defaults-handlers-blocked-child-kill PASS')==2 and raw.count('QUEUED INIT nonleader-exec PASS')==1
                if args.workload=='ipv4_basic':passed=passed and ipv4_basic_output(raw,cpus)
                if args.workload=='futex':
                    lines,expected=futex_lines(raw,cpus);passed=passed and lines==expected
                if args.workload=='unix_named':passed=not code and unix_named_output(raw,False) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='unix_control':passed=not code and unix_control_output(raw,False,cpus) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='unix_seqpacket':passed=not code and unix_seqpacket_output(raw,False,cpus) and ('Linux LA root application passed' in raw if platform=='linux' else unix_seqpacket_owners(raw,'loongarch'))
                if args.workload=='sysv_msg':passed=not code and sysv_msg_output(raw,cpus) and ('Linux LA root application passed' in raw if platform=='linux' else unix_seqpacket_owners(raw,'loongarch'))
                if args.workload=='nproc':passed=not code and nproc_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='futex_vector':passed=not code and futex_vector_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='pi':passed=not code and pi_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='remount':passed=not code and remount_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='mount_bind':passed=not code and mount_bind_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='mount_namespace':passed=not code and mount_namespace_output(raw) and profile.root_success(raw,0)
                if args.workload=='mount_move':passed=not code and mount_move_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='chroot':passed=not code and chroot_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='proc_thread_resources':passed=not code and proc_thread_resources_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='clone_resources':passed=not code and clone_resources_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='cgroup':passed=not code and cgroup_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='core_dump':passed=not code and core_dump_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='exec_capacity':passed=not code and exec_capacity_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='execveat':passed=not code and execveat_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='mount_attributes':passed=not code and mount_attributes_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='shm_query':passed=not code and shm_query_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='shm_lock':passed=not code and shm_lock_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='madvise':passed=not code and madvise_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_poweroff_success(raw))
                if args.workload=='acl':passed=not code and acl_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='vdso_dontneed':passed=not code and vdso_dontneed_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='bpf_abi':passed=not code and 'BPF ABI PASS' in raw and (platform=='linux' or profile.root_success(raw,0))
                if args.workload=='vdso_time':passed=not code and 'VDSO TIME PASS' in raw and profile.root_success(raw,0)
                if args.workload=='kcmp':passed=not code and kcmp_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='ioprio':passed=not code and ioprio_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='memlock':passed=not code and memlock_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='pidfd':passed=not code and pidfd_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='rt':
                    cleanup = ('Linux LA root application passed' in raw if platform=='linux'
                               else profile.root_success(raw,0) or profile.root_poweroff_success(raw))
                    passed = not code and rt_output(raw) and cleanup
                if args.workload=='ipc_proc':passed=not code and ipc_proc_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='cpu':passed=not code and cpu_output(raw,cpus) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='memory':passed=not code and memory_output(raw) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                if args.workload=='sysv_sem':passed=not code and sysv_sem_output(raw,cpus) and ('Linux LA root application passed' in raw if platform=='linux' else unix_seqpacket_owners(raw,'loongarch'))
                if args.workload=='mremap':passed=not code and mremap_output(raw,cpus) and ('Linux LA root application passed' in raw if platform=='linux' else profile.root_success(raw,0))
                row={'passed':passed,'qemu_returncode':code,'kernel_sha256':digest(snapshot),'command':command,
                    'owner_baseline_checked':platform=='boaros'}
                metadata['runs'][case.name]=row
                (work/'result.json').write_text(json.dumps(metadata,indent=2)+'\n')
                print(platform,memory,'PASS' if passed else 'FAIL',work,flush=True)
                if not passed:print('\n'.join(raw.splitlines()[-20:]));return 1
                with (case/'fsck.log').open('w') as log:subprocess.run(['e2fsck','-fn',str(image)],stdout=log,stderr=subprocess.STDOUT,check=True)
                if args.workload=='core_dump':core_dump_extract(image,case)
                image.unlink();snapshot.unlink()
    return 0

def run_smp(args):
    sys.path.insert(0,str(ROOT/'tests/smp'))
    from user import boot_user,identity
    output=args.output or ROOT/'build/network'/('socket-smp-'+str(time.time_ns()))
    output.mkdir(parents=True,exist_ok=False)
    compiler=Path('/usr/bin/riscv64-linux-gnu-gcc') if args.libc=='glibc' else Path(os.environ.get('MUSL_CC') or ROOT/'build/riscv/musl-root/bin/musl-gcc')
    program=output/'program'
    compile_command=[str(compiler),*PROFILES['riscv'].musl_flags(compiler),
        *(['-Wl,--dynamic-linker=/lib/ld-musl-riscv64.so.1'] if args.dynamic else ['-static']),*(['-DEVENT_SMOKE=1'] if args.workload=='event' and not args.observe else []),'-O2','-pthread','-Wall','-Wextra','-Werror',
        str(workload_source(args.workload)),'-o',str(program)]
    with (output/'compile.log').open('w') as log:subprocess.run(compile_command,stdout=log,stderr=subprocess.STDOUT,check=True)
    (output/'compile-command.json').write_text(json.dumps(compile_command,indent=2)+'\n')
    variants=[]
    if args.only!='boaros':
        reference=ROOT/'tests/smp/linux-user.config'
        if args.workload=='madvise':
            reference=output/'linux-swap.config'
            reference.write_text((ROOT/'tests/smp/linux-user.config').read_text()+'\nCONFIG_SWAP=y\n')
        linux,linux_identity=harness.linux_build(reference)
        config=(linux.parents[3]/'.config').read_text()
        if 'CONFIG_NR_CPUS=8' not in config:raise RuntimeError('eight-CPU reference required')
        variants.append(('linux',linux))
    if args.only!='linux':variants.append(('boaros',args.kernel or ROOT/'kernel-rv'))
    originals=variants;variants=[]
    for name,kernel in originals:
        snapshot=output/(name+'-kernel');shutil.copyfile(kernel,snapshot);variants.append((name,snapshot))
    report={'program':identity(program),'dynamic':args.dynamic,'runs':[],'status':'running'}
    (output/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    expected=[f'SOCKET-SMP CASE {name} OK' for name in ('ipv4-tcp','ipv6-tcp','ipv4-udp','ipv6-udp','unix-stream','unix-dgram','blocking-close-reuse-cancel','fault-empty-trunc-timeout-sendfile','shared-readers-writers','remote-epoll-oneshot-nested')]+['SOCKET-SMP END 10']
    pipe=args.workload=='pipe';event=args.workload=='event';altstack=args.workload=='altstack'
    unix_named=args.workload=='unix_named'
    unix_control=args.workload=='unix_control'
    unix_seqpacket=args.workload=='unix_seqpacket'
    sysv_sem=args.workload=='sysv_sem'
    sysv_msg=args.workload=='sysv_msg';memory_workload=args.workload=='memory';cpu_workload=args.workload=='cpu'
    mremap=args.workload=='mremap'
    futex=args.workload=='futex'
    posix=args.workload=='posix'
    queued=args.workload=='queued'
    if altstack:expected=[f'ALTSTACK CASE {name} OK' for name in ('abi','frames','bad-stacks','lifecycle','threads')]+['ALTSTACK CASE copy-races SKIP','ALTSTACK END 6']
    if event:expected=[f'EVENT CASE {name} OK' for name in ('counter-flags-limit','vectors-fault-alias','timer-clocks-periodic','timer-fault-commit','eventfd-direct','eventfd-epoll','timerfd-remote','lifecycle-close-reuse-signal-exec')]+['EVENT END 8']
    if pipe:expected=[f'PIPE CASE {name} OK' for name in ('stream-one','stream-four','ppoll-four','pselect-four','epoll-four','close-reuse-eof-signal','vectors-fault-fifo-sendfile-mixed-poll','epoll-modes-fault-rearm')]+['PIPE END 8']
    try:
        for cpus in args.cpus or [4]:
            for memory in args.memory or ['512M']:
                if posix:expected=['POSIX CASE objects OK','POSIX CASE faults-quota OK','POSIX CASE lifecycle OK','POSIX CASE wall OK','POSIX CASE shared-standard-signal OK','POSIX CASE periodic-overrun OK','POSIX CASE stale-ignore-forged OK','POSIX CASE exec-pending OK','POSIX CASE cpu-clocks OK','POSIX CASE cpu-target-exit OK','POSIX CASE handler-libc-thread OK','POSIX CASE native-output-fault OK','POSIX CASE pending-oneshot OK','POSIX CASE group-controls OK','POSIX CASE caller-cpus OK','POSIX END failures=0']
                if queued:expected=[f'QUEUED THREADS mode={mode} cpus={cpus} OK' for mode in range(4)]
                folder=output/f'{cpus}cpu-{memory}';folder.mkdir()
                fixture=harness.fixture(folder,program)
                if args.workload=='chroot':chroot_fixture(fixture,folder,'riscv')
                if args.performance:
                    marker=folder/'performance';marker.write_text('fixed network performance workload\n')
                    batch=folder/'performance.debugfs';batch.write_text(f'write "{marker.resolve()}" /performance\n')
                    harness.run_logged(['debugfs','-w','-f',str(batch),str(fixture)],folder/'performance-install.log')
                    if args.workload=='sendfile_tcp':sendfile_tcp_fixture(fixture,folder)
                if args.dynamic:
                    loader=ROOT/'build/riscv/musl-root/lib/libc.so'
                    batch=folder/'loader.debugfs';batch.write_text(f'mkdir /lib\nwrite "{loader}" /lib/ld-musl-riscv64.so.1\nset_inode_field /lib/ld-musl-riscv64.so.1 mode 0100755\n')
                    harness.run_logged(['debugfs','-w','-f',str(batch),str(fixture)],folder/'loader.log')
                for target,kernel in variants:
                    disk=folder/(target+'.img');shutil.copyfile(fixture,disk)
                    if target=='linux' and args.workload=='ipv4_basic':ipv4_reference_fixture(disk,folder)
                    if target=='boaros' and args.observe:
                        marker=folder/'socket-observer';marker.write_text('private correctness observations\n')
                        batch=folder/'observer.debugfs';batch.write_text(f'write "{marker.resolve()}" /'+('futex-observer' if futex else 'posix-observer' if posix else 'queued-observer' if queued else 'altstack-observer' if altstack else 'event-observer' if event else 'pipe-observer' if pipe else 'socket-observer')+'\n')
                        harness.run_logged(['debugfs','-w','-f',str(batch),str(disk)],folder/'observer-install.log')
                    raw,record,_=boot_user('qemu-system-riscv64',args.firmware,str(kernel.resolve()),disk,memory,cpus,folder,target=='linux')
                    lines=[line[line.index('SOCKET-SMP '):] for line in raw.replace('\r','').splitlines() if 'SOCKET-SMP ' in line]
                    if posix:lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('POSIX ')]
                    if queued:lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('QUEUED ')]
                    if pipe:lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('PIPE CASE ') or line.startswith('PIPE END ')]
                    if event:lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('EVENT CASE ') or line.startswith('EVENT END ')]
                    if altstack:
                        lines=[line for line in raw.replace('\r','').splitlines() if line.startswith('ALTSTACK CASE ') or line.startswith('ALTSTACK END ')]
                        expected[-2]='ALTSTACK CASE copy-races '+('OK' if target=='boaros' and args.observe and cpus>1 else 'SKIP')
                    if queued:expected=['QUEUED INIT defaults-handlers-blocked-child-kill PASS']+[f'QUEUED THREADS mode={mode} cpus={cpus} OK' for mode in range(4)]+['QUEUED COMPETE OK']+(['QUEUED CONTROL callback-source-exit OK','QUEUED CONTROL prepared-leader-exit OK','QUEUED CONTROL prepared-thread-exec OK'] if target=='boaros' and args.observe and cpus>1 else ['QUEUED CONTROL SKIP'])+['QUEUED INIT defaults-handlers-blocked-child-kill PASS','QUEUED INIT nonleader-exec PASS','QUEUED END failures=0']
                    if futex:lines,expected=futex_lines(raw,cpus)
                    passed=bool(expected) and lines==expected and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='ipv4_basic':passed=ipv4_basic_output(raw,cpus) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='interface':passed='NETWORK PASS interface' in raw and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='sendfile_tcp':passed=sendfile_tcp_output(raw,args.performance) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if unix_named:passed=unix_named_output(raw,args.performance) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if unix_control:passed=unix_control_output(raw,args.performance,cpus) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if unix_seqpacket:passed=unix_seqpacket_output(raw,args.performance,cpus) and (target=='linux' or unix_seqpacket_owners(raw,'riscv'))
                    if sysv_msg:passed=sysv_msg_output(raw,cpus) and (target=='linux' or unix_seqpacket_owners(raw,'riscv'))
                    if memory_workload:
                        online=[int(v) for v in re.findall(r'^BoarOS: SMP online logical=(\d+) hart=0x[0-9a-f]+\r?$',raw,re.M)]
                        passed=memory_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0) and online==list(range(1,cpus)))
                    if args.workload=='nproc':passed=not record['returncode'] and nproc_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='futex_vector':passed=not record['returncode'] and futex_vector_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='pi':passed=not record['returncode'] and pi_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='remount':passed=not record['returncode'] and remount_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='mount_bind':passed=not record['returncode'] and mount_bind_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='mount_namespace':passed=not record['returncode'] and mount_namespace_output(raw) and PROFILES['riscv'].root_success(raw,0)
                    if args.workload=='mount_move':passed=not record['returncode'] and mount_move_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='chroot':passed=not record['returncode'] and chroot_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='proc_thread_resources':passed=not record['returncode'] and proc_thread_resources_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='clone_resources':passed=not record['returncode'] and clone_resources_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='cgroup':passed=not record['returncode'] and cgroup_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='core_dump':passed=not record['returncode'] and core_dump_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='exec_capacity':passed=not record['returncode'] and exec_capacity_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='execveat':passed=not record['returncode'] and execveat_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='mount_attributes':passed=not record['returncode'] and mount_attributes_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='shm_query':passed=not record['returncode'] and shm_query_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='shm_lock':passed=not record['returncode'] and shm_lock_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='madvise':passed=not record['returncode'] and madvise_output(raw) and (target=='linux' or PROFILES['riscv'].root_poweroff_success(raw))
                    if args.workload=='acl':passed=not record['returncode'] and acl_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='vdso_dontneed':passed=not record['returncode'] and vdso_dontneed_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='bpf_abi':passed=not record['returncode'] and 'BPF ABI PASS' in raw and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='vdso_time':passed=not record['returncode'] and 'VDSO TIME PASS' in raw and PROFILES['riscv'].root_success(raw,0)
                    if args.workload=='kcmp':passed=not record['returncode'] and kcmp_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='ioprio':passed=not record['returncode'] and ioprio_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='memlock':passed=not record['returncode'] and memlock_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='pidfd':passed=not record['returncode'] and pidfd_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if args.workload=='rt':
                        profile = PROFILES['riscv']
                        cleanup = (target=='linux' or profile.root_success(raw,0) or
                                   profile.root_poweroff_success(raw))
                        passed = not record['returncode'] and rt_output(raw) and cleanup
                    if target=='boaros' and args.workload in ('nproc','rt','pidfd','memlock','acl','vdso_dontneed','bpf_abi','vdso_time','kcmp','ioprio','madvise','shm_lock','shm_query','mount_attributes','remount','mount_bind','mount_move','mount_namespace','execveat','exec_capacity','core_dump','cgroup','chroot','proc_thread_resources','clone_resources','pi','futex_vector'):
                        online=[int(v) for v in re.findall(r'^BoarOS: SMP online logical=(\d+) hart=0x[0-9a-f]+\r?$',raw,re.M)]
                        passed=passed and online==list(range(1,cpus))
                    if args.workload=='ipc_proc':passed=not record['returncode'] and ipc_proc_output(raw) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if cpu_workload:passed=cpu_output(raw,cpus) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    if sysv_sem:passed=sysv_sem_output(raw,cpus) and (target=='linux' or unix_seqpacket_owners(raw,'riscv'))
                    if mremap:passed=mremap_output(raw,cpus) and (target=='linux' or PROFILES['riscv'].root_success(raw,0))
                    observations=None
                    if target=='boaros' and args.observe and not pipe and not event and not altstack and not queued and not posix and not futex and not mremap and not unix_named and not unix_control and not unix_seqpacket and not sysv_sem and not sysv_msg and not memory_workload and not cpu_workload and args.workload not in ('ipc_proc','rt','nproc','pidfd','memlock','acl','vdso_dontneed','bpf_abi','vdso_time','kcmp','ioprio','madvise','shm_lock','shm_query','mount_attributes','remount','mount_bind','mount_move','mount_namespace','execveat','exec_capacity','core_dump','cgroup','chroot','proc_thread_resources','clone_resources','pi','futex_vector'):
                        matches=re.findall(r'SOCKET caller cpu=(0x[0-9a-f]+) operations=(0x[0-9a-f]+) copy-bytes=(0x[0-9a-f]+) pins=(0x[0-9a-f]+) waits=(0x[0-9a-f]+)',raw)
                        observations=[[int(value,16) for value in row] for row in matches]
                        active=[row for row in observations if row[0]<cpus]
                        holds=re.findall(r'SOCKET controlled rx=(0x[0-9a-f]+) tx-pin=(0x[0-9a-f]+) callback=(0x[0-9a-f]+)',raw)
                        controlled=[line for line in raw.replace('\r','').splitlines() if line.startswith('SOCKET-CONTROL ')]
                        passed=passed and len(active)==cpus and {row[0] for row in active}==set(range(cpus)) and all(all(row[1:]) for row in active)
                        passed=passed and len(holds)==1 and all(int(value,16)==1 for value in holds[0]) and controlled==[
                            'SOCKET-CONTROL reservation-append-last-close OK','SOCKET-CONTROL tx-pin-remote-mprotect OK','SOCKET-CONTROL callback-borrow-del-close OK']
                        passed=passed and bool(re.search(r'SOCKET CPU0 protocol-calls=0x[1-9a-f][0-9a-f]*',raw))
                    if target=='boaros' and args.observe and pipe:
                        observations=[[int(v,16) for v in row] for row in re.findall(r'PIPE caller cpu=(0x[0-9a-f]+) reads=(0x[0-9a-f]+) writes=(0x[0-9a-f]+) queries=(0x[0-9a-f]+) epoll-queries=(0x[0-9a-f]+) event-bytes=(0x[0-9a-f]+)',raw)]
                        active=[row for row in observations if row[0]<cpus]
                        passed=passed and len(active)==cpus and {row[0] for row in active}==set(range(cpus)) and all(all(row[1:]) for row in active)
                    if target=='boaros' and args.observe and event:
                        observations=[[int(v,16) for v in row] for row in re.findall(r'EVENT caller cpu=(0x[0-9a-f]+) io=(0x[0-9a-f]+) completed-bytes=(0x[0-9a-f]+) pins=(0x[0-9a-f]+) timers=(0x[0-9a-f]+)',raw)]
                        active=[row for row in observations if row[0]<cpus]
                        passed=passed and len(active)==cpus and {row[0] for row in active}==set(range(cpus)) and all(all(row[1:]) for row in active) and bool(re.search(r'EVENT CPU0 expiry=0x[1-9a-f][0-9a-f]*',raw))
                    if target=='boaros' and args.observe and altstack:
                        observations=[[int(v,16) for v in row] for row in re.findall(r'ALTSTACK caller cpu=(0x[0-9a-f]+) frames=(0x[0-9a-f]+) returns=(0x[0-9a-f]+)',raw)]
                        active=[row for row in observations if row[0]<cpus]
                        passed=passed and len(active)==cpus and {row[0] for row in active}==set(range(cpus)) and all(all(row[1:]) for row in active) and all(not any(row[1:]) for row in observations if row[0]>=cpus)
                    if target=='boaros' and args.observe and posix:
                        observations=[[int(v,16) for v in row] for row in re.findall(r'POSIX caller cpu=(0x[0-9a-f]+) settings=(0x[0-9a-f]+) consumers=(0x[0-9a-f]+)',raw)]
                        active=[row for row in observations if row[0]<cpus]
                        passed=passed and len(active)==cpus and all(all(row[1:]) for row in active) and 'POSIX expiry CPU0 OK' in raw
                    if target=='boaros' and args.observe and futex:
                        observations=[[int(v,16) for v in row] for row in re.findall(r'FUTEX caller cpu=(0x[0-9a-f]+) reads=(0x[0-9a-f]+) updates=(0x[0-9a-f]+) keys=(0x[0-9a-f]+)',raw)]
                        active=[row for row in observations if row[0]<cpus]
                        passed=passed and len(active)==cpus and all(all(row[1:]) for row in active)
                    if target=='boaros' and args.observe and queued:
                        observations=[[int(v,16) for v in row] for row in re.findall(r'QUEUED caller cpu=(0x[0-9a-f]+) waits=(0x[0-9a-f]+) reads=(0x[0-9a-f]+) queries=(0x[0-9a-f]+) sends=(0x[0-9a-f]+)',raw)]
                        active=[row for row in observations if row[0]<cpus]
                        passed=passed and 'QUEUED send-mismatch=0x0' in raw and len(active)==cpus and all(all(row[1:]) for row in active)
                        passed=passed and 'QUEUED source-holds=0x1 prepared-holds=0x2' in raw and 'QUEUED CONTROL prepared-thread-exec OK' in raw
                    row=dict(target=target,cpus=cpus,memory=memory,passed=passed,observations=observations,**record);report['runs'].append(row)
                    print(target,cpus,memory,'PASS' if passed else 'FAIL',output,flush=True)
                    if not passed:raise RuntimeError('socket SMP stream or owner cleanup failed: '+str(folder))
                    with (folder/(target+'-fsck.log')).open('w') as log:subprocess.run(['e2fsck','-fn',str(disk)],stdout=log,stderr=subprocess.STDOUT,check=True)
                    if args.workload=='core_dump':core_dump_extract(disk,folder)
                    disk.unlink()
                fixture.unlink()
        report['status']='passed'
    except Exception as error:
        report.update(status='failed',error=str(error));raise
    finally:(output/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    return 0

def main(default_arch="riscv"):
    parser=argparse.ArgumentParser(__doc__)
    parser.add_argument('--only',choices=('linux','boaros'))
    parser.add_argument('--workload',choices=('ipv4_basic','contract','content','timer','budget','interface','sendfile','sendfile_tcp','admission','unix_sender','unix_named','unix_control','unix_seqpacket','smp','epoll','pipe','event','altstack','queued','posix','futex','mremap','sysv_sem','sysv_msg','memory','cpu','ipc_proc','rt','nproc','pidfd','memlock','acl','vdso_dontneed','bpf_abi','vdso_time','kcmp','ioprio','madvise','shm_lock','shm_query','mount_attributes','remount','mount_bind','mount_move','mount_namespace','execveat','exec_capacity','core_dump','cgroup','chroot','proc_thread_resources','clone_resources','pi','futex_vector'),default='contract')
    parser.add_argument('--platform-config',choices=('fixture','official'),default='fixture')
    parser.add_argument('--arch',choices=('riscv','loongarch'),default=default_arch)
    parser.add_argument('--memory',action='append',choices=('512M','1G'))
    parser.add_argument('--kernel',type=Path)
    parser.add_argument('--cpus',action='append',type=int,choices=(1,2,4))
    parser.add_argument('--performance',action='store_true',help='run fixed network traffic via /performance')
    parser.add_argument('--dynamic',action='store_true')
    parser.add_argument('--libc',choices=('musl','glibc'),default='musl')
    parser.add_argument('--observe',action='store_true')
    parser.add_argument('--output',type=Path)
    parser.add_argument('--firmware',default='default')
    args=parser.parse_args()
    if args.workload == 'vdso_time':
        if args.only == 'linux': parser.error('vdso_time checks the BoarOS VVAR layout')
        args.only = 'boaros'
    if args.dynamic and args.libc=='glibc':parser.error('glibc direct consumer uses the static target toolchain')
    if args.performance and args.arch!='riscv':parser.error('--performance requires the RISC-V SMP runner')
    if args.performance and args.workload not in ('unix_named','unix_control','unix_seqpacket','sendfile_tcp'):parser.error('--performance requires --workload unix_named, unix_control, unix_seqpacket or sendfile_tcp')
    if (args.workload in ('interface','ipv4_basic') and args.cpus and max(args.cpus) > 1) or (args.workload in ('sendfile_tcp','unix_named','unix_control','unix_seqpacket','smp','pipe','event','altstack','queued','posix','futex','mremap','sysv_sem','sysv_msg','memory','cpu','ipc_proc','rt','nproc','pidfd','memlock','acl','vdso_dontneed','bpf_abi','vdso_time','kcmp','ioprio','madvise','shm_lock','shm_query','mount_attributes','remount','mount_bind','mount_move','mount_namespace','execveat','exec_capacity','core_dump','cgroup','chroot','proc_thread_resources','clone_resources','pi','futex_vector') and args.arch=='riscv'):
        if args.arch == 'riscv': return run_smp(args)
    if args.arch=='riscv' and args.platform_config=='official' and args.memory and args.memory!=['1G']:
        parser.error('official profile requires 1G')
    if args.arch=='loongarch':return run_loongarch(args)
    args.kernel=args.kernel or ROOT/'kernel-rv'
    work=ROOT/'build/network'/('contract-'+str(time.time_ns()))
    work.mkdir(parents=True)
    program=work/'init'
    compiler=Path('/usr/bin/riscv64-linux-gnu-gcc') if args.libc=='glibc' else Path(os.environ.get('MUSL_CC') or ROOT/'build/riscv/musl-root/bin/musl-gcc')
    subprocess.run([str(compiler),*PROFILES['riscv'].musl_flags(compiler),'-static','-O2','-pthread','-Wall','-Wextra','-Werror',
                    str(workload_source(args.workload)),'-o',str(program)],check=True)
    image=harness.fixture(work,program)
    metadata={'program_sha256':digest(program),'fixture_sha256':digest(image),'runs':{}}
    variants=[]
    if args.only!='boaros':
        linux,identity=(harness.linux_build(ROOT/'tests/userland/network-linux.config') if args.workload=='ipv4_basic' else harness.fixed_linux_image(None))
        metadata['linux']=identity;variants.append(('linux',linux))
    if args.only!='linux':variants.append(('boaros',args.kernel))
    qemu=os.environ.get('QEMU_RISCV64','qemu-system-riscv64')
    metadata['qemu']=subprocess.check_output([qemu,'--version'],text=True)
    for name,kernel in variants:
        snapshot=work/(name+'-kernel');shutil.copyfile(kernel,snapshot)
        memories=args.memory or (('1G',) if args.platform_config=='official' else ('512M',))
        for memory in memories:
            label=name if len(memories)==1 else name+'-'+memory
            disk=work/(label+'.img');shutil.copyfile(image,disk)
            if name=='linux' and args.workload=='ipv4_basic':ipv4_reference_fixture(disk,work)
            command=[qemu,'-machine','virt','-bios','default','-kernel',str(snapshot),'-m',memory,'-smp','1',
                     '-nographic','-no-reboot','-drive',f'file={disk},if=none,format=raw,id=root',
                     '-device','virtio-blk-device,drive=root,bus=virtio-mmio-bus.0']
            if args.platform_config=='official':
                command+=['-device','virtio-net-device,netdev=net','-netdev','user,id=net','-rtc','base=utc']
            if name=='linux':command+=['-append','root=/dev/vda rw rootwait console=ttyS0 init=/init loglevel=0 panic=-1']
            log=work/(label+'.log')
            try:harness.run_logged(command,log,60)
            except (RuntimeError,TimeoutError):pass
            raw=log.read_text(errors='replace')
            passed=('POSIX END failures=0' if args.workload=='posix' else 'QUEUED END failures=0' if args.workload=='queued' else 'ALTSTACK END 6' if args.workload=='altstack' else 'EPOLL PASS delivery' if args.workload=='epoll' else 'PIPE END 8' if args.workload=='pipe' else f'NETWORK PASS {args.workload}') in raw
            if args.workload=='queued':passed=passed and raw.count('QUEUED INIT defaults-handlers-blocked-child-kill PASS')==2 and raw.count('QUEUED INIT nonleader-exec PASS')==1
            if args.workload=='ipv4_basic':passed=passed and ipv4_basic_output(raw)
            if name=='boaros':passed=passed and 'heap-live=0x0; shutting down' in raw and 'exited status=0x0 ' in raw
            metadata['runs'][label]={'passed':passed,'memory':memory,'kernel_sha256':digest(snapshot),'command':command}
            print(name,memory,'PASS' if passed else 'FAIL',work)
            if not passed:print('\n'.join(raw.splitlines()[-8:]))
    (work/'result.json').write_text(json.dumps(metadata,indent=2)+'\n')
    if not all(row['passed'] for row in metadata['runs'].values()):return 1
    for path in work.glob('*.img'):path.unlink()
    return 0

if __name__=='__main__':sys.exit(main())
