"""Immutable target facts shared by native platform acceptance runners."""
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
ROOT=Path(__file__).resolve().parents[1]
@dataclass(frozen=True)
class ArchitectureProfile:
    name: str
    page_size: int
    qemu: str
    compiler: str
    raw_flags: tuple
    kernel: str
    def musl_flags(self,compiler):
        if self.name=='loongarch':return [*self.raw_flags,'-Wl,-z,max-page-size=16384']
        # GCC 13 无此新选项；仅支持它的编译器需要禁止隐式链接 libatomic。
        probe=subprocess.run([str(compiler),'-fno-link-libatomic','-E','-x','c','/dev/null'],
                             stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        return ['-fno-link-libatomic'] if probe.returncode==0 else []
    def boot(self,qemu,kernel,memory):
        command=[qemu,'-machine','virt','-smp','1','-m',memory,'-kernel',str(kernel),'-nographic','-no-reboot']
        if self.name == 'aarch64':
            command[2] = 'virt,gic-version=3'
            return command + ['-cpu', 'cortex-a57', '-global', 'virtio-mmio.force-legacy=off']
        return command+(['-cpu','la464','-global','ls7a_rtc.toy-enabled=on'] if self.name=='loongarch' else ['-bios','default'])
    def linux_kernel(self, *, noswap=False):
        if self.name=='loongarch':
            image=ROOT/('build/linux-la-platform-noswap/vmlinux' if noswap else 'build/linux-la-platform/vmlinux')
            identity=json.loads((image.parent/'boaros-identity.json').read_text())
            revision=next(row.split('\t')[4] for row in (ROOT/'references/sources.tsv').read_text().splitlines() if row.startswith('snapshot\tlinux\t'))
            actual=subprocess.check_output(['git','-C',str(ROOT/'references/linux'),'rev-parse','HEAD'],text=True).strip()
            configuration=image.parent/'.config'
            if noswap and ('# CONFIG_SWAP is not set' not in configuration.read_text() or
                identity.get('profile')!='la64-16kb-3level-virt-platform-noswap-v1'):
                raise RuntimeError('LA reference Linux no-swap profile mismatch')
            if identity['revision']!=revision or actual!=revision or 'CONFIG_16KB_3LEVEL=y' not in configuration.read_text():
                raise RuntimeError('LA reference Linux revision/page configuration mismatch')
            if hashlib.sha256(configuration.read_bytes()).hexdigest()!=identity.get('configuration_sha256') or hashlib.sha256(image.read_bytes()).hexdigest()!=identity.get('image_sha256'):
                raise RuntimeError('LA reference Linux content mismatch; run prepare-la-linux-platform')
            return image
        sys.path.insert(0,str(ROOT/'tests/diff-abi'))
        import harness
        return harness.linux_build()[0]
    def block(self,transport):
        if self.name=='loongarch':return 'virtio-blk-pci,drive=root,addr=1,disable-legacy=on'
        return 'virtio-blk-device,drive=root,bus=virtio-mmio-bus.0'
    def rng(self):
        return ('virtio-rng-pci,rng=entropy,addr=9,disable-legacy=on' if self.name=='loongarch'
                else 'virtio-rng-device,rng=entropy,bus=virtio-mmio-bus.5')
    def root_poweroff_success(self,text):
        # The caller checks the completed program result separately.
        if self.name == 'aarch64':
            return ('AArch64 root and device owners released\nAArch64 reboot action=poweroff\n' in text and
                    'AArch64 boot exception' not in text and aarch64_root_exit(text) in ((1, 0), (4, 9)))
        released=('LA root owners released;' in text and ' heap-live=0' in text) if self.name=='loongarch' else 'BoarOS: task stacks released=' in text
        return released and 'BoarOS: root owners released; reboot action=poweroff command=\n' in text.replace('\r','') and 'root finish failure' not in text
    def root_success(self,text,status):
        if self.name == 'aarch64':
            return ('AArch64 root and device owners released' in text and
                    'AArch64 boot exception' not in text and
                    aarch64_root_exit(text) == (1, status))
        if self.name=='loongarch':
            return f'LA PID 1 exited reason=0x0000000000000001 status=0x{status:016x}' in text and 'LA root owners released' in text
        return f'PID 1 exited status=0x{status:x} ' in text and 'heap-live=0x0' in text and 'root finish failure' not in text
PROFILES={
    'riscv':ArchitectureProfile('riscv',4096,'qemu-system-riscv64','riscv64-elf-gcc',
        ('-march=rv64imac_zicsr_zifencei','-mabi=lp64','-mcmodel=medany'),'kernel-rv'),
    'loongarch':ArchitectureProfile('loongarch',16384,'build/qemu-la-rtc/qemu-system-loongarch64',
        'loongarch64-unknown-linux-gnu-gcc',('-mabi=lp64s','-msoft-float','-mno-lsx','-mno-lasx'),'kernel-la')}
AARCH64_PROFILE = ArchitectureProfile('aarch64', 4096, 'qemu-system-aarch64', 'aarch64-linux-gnu-gcc',
                                      ('-mno-outline-atomics', '-Wl,-z,max-page-size=4096'),
                                      'build/aarch64/program-inventory-kernel/Image')


def aarch64_root_exit(text):
    rows = re.findall(r'^AArch64 PID 1 exited, reason=(0x[\da-f]+)\n'
                      r'AArch64 PID 1 exit status=(0x[\da-f]+)$', text, re.M)
    if len(rows) == 1:
        return tuple(int(value, 16) for value in rows[0])


AARCH64_USER_CPU = re.compile(
    r'^AArch64 user CPU (\d+)\n  traps=(0x[\da-f]+)\n  returns=(0x[\da-f]+)\n'
    r'  local IRQs=(0x[\da-f]+)\n  syscalls=(0x[\da-f]+)\n  instruction requests=(0x[\da-f]+)$', re.M)


def aarch64_user_cpu_records(text, cpus):
    rows = AARCH64_USER_CPU.findall(text)
    records = {int(row[0]): tuple(int(value, 16) for value in row[1:]) for row in rows}
    if len(rows) != cpus or set(records) != set(range(cpus)):
        raise RuntimeError('missing or duplicate per-CPU execution reports')
    return records


def aarch64_pci_root_success(text, cpus, *, require_pin_irq=True):
    text = text.replace('\r', '')
    irq = re.search(r'^AArch64 PCI interrupts=(0x[\da-f]+)$', text, re.MULTILINE)
    return bool((not require_pin_irq or irq and int(irq[1], 16) > 0) and
                re.search(r'^AArch64 PID 1 exited, reason=0x0*1\nAArch64 PID 1 exit status=0x0+\n',
                          text, re.MULTILINE) and
                'AArch64 root and device owners released' in text and
                (cpus == 1 or (f'AArch64 SMP online={cpus}\n' in text and
                               'AArch64 secondary CPUs parked' in text)))


AARCH64_SMMUV3_EVENTS = (
    'smmuv3_translate_success', 'smmuv3_translate_abort', 'smmuv3_translate_bypass',
    'smmuv3_translate_disable', 'smmuv3_cmdq_opcode', 'smmuv3_cmdq_cfgi_ste', 'smmuv3_cmdq_tlbi_s12_vmid',
    'smmuv3_propagate_event',
)


def aarch64_verify_smmuv3(text, trace, requesters, *, require_doorbell=False, isolated_devices=1):
    if ('AArch64 SMMUv3 stage-2 PCI DMA translation enabled' not in text or
            'AArch64 SMMUv3 translation tables reclaimed' not in text):
        raise RuntimeError('SMMUv3 was not successfully started and reclaimed')
    success = re.compile(
        r'smmuv3_translate_success .* sid=(0x[0-9a-f]+) iova=(0x[0-9a-f]+) '
        r'translated=(0x[0-9a-f]+) perm=(0x[0-9a-f]+) stage=(\d+)'
    )
    seen = set()
    doorbells = set()
    commands = set()
    streams = set()
    invalidations = {}
    with trace.open() as log:
        for line in log:
            if line.startswith(('smmuv3_translate_abort', 'smmuv3_translate_bypass',
                                'smmuv3_translate_disable', 'smmuv3_propagate_event')):
                raise RuntimeError(f'DMA aborted or bypassed SMMUv3: {line.strip()}')
            if line.startswith('smmuv3_cmdq_opcode'):
                commands.add(line.split()[-1])
            stream = re.match(r'smmuv3_cmdq_cfgi_ste streamid= (0x[0-9a-f]+)', line)
            if stream:
                streams.add(int(stream[1], 16))
            invalidation = re.match(r'smmuv3_cmdq_tlbi_s12_vmid vmid=(\d+)', line)
            if invalidation:
                vmid = int(invalidation[1])
                invalidations[vmid] = invalidations.get(vmid, 0) + 1
            match = success.match(line)
            if match:
                requester, iova, physical, permissions, stage = (int(field, 0) for field in match.groups())
                if iova != physical or stage != 2:
                    raise RuntimeError(f'wrong DMA translation: {line.strip()}')
                if iova >= 0x40000000:  # Start of RAM on QEMU virt.
                    seen.add(requester)
                elif permissions == 2:  # Stage-2 write-only ITS doorbell page.
                    doorbells.add(requester)
    if not requesters <= seen or (require_doorbell and not requesters <= doorbells):
        raise RuntimeError(f'missing stage-2 DMA from {requesters - seen}, ITS writes from {requesters - doorbells}')
    if not {'SMMU_CMD_CFGI_STE_RANGE', 'SMMU_CMD_TLBI_NSNH_ALL', 'SMMU_CMD_SYNC'} <= commands:
        raise RuntimeError(f'missing SMMUv3 configuration/cache synchronization commands: {commands}')
    if (not requesters <= streams or 0 in invalidations or len(invalidations) < isolated_devices or
            any(count < 2 for count in invalidations.values())):
        raise RuntimeError(f'missing per-stream attach or isolated buffer map/unmap commands: {invalidations}')
