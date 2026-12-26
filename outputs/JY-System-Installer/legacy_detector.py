"""Heuristic media recognition only, never an installation backend."""
import re

def detect_legacy(files):
    files = {path.replace('\\', '/').lower(): size for path, size in files.items()}
    candidates = []
    def add(name, evidence, architecture=None):
        candidates.append({'name': name, 'evidence': evidence, 'architecture': architecture,
                           'confidence': 'heuristic'})
    # x64 NT media can share bootstrap files in I386 while setup is in AMD64.
    x64_evidence = []
    for filename in ('txtsetup.sif', 'setupldr.bin', 'winnt32.exe'):
        found = next((folder + '/' + filename for folder in ('amd64', 'i386')
                      if files.get(folder + '/' + filename, 0) > 0), None)
        if found:
            x64_evidence.append(found)
    has_x64_setup = any(files.get('amd64/' + filename, 0) > 0
                        for filename in ('txtsetup.sif', 'winnt32.exe'))
    x64_detected = len(x64_evidence) == 3 and has_x64_setup
    if x64_detected:
        markers = [name for name in ('win51ap', 'win51as', 'win51aa', 'win51ab', 'win51ad') if name in files]
        xp = 'win51ap' in markers
        server = any(name != 'win51ap' for name in markers)
        name = ('Windows XP Professional x64 / Windows Server 2003 x64（标志冲突）' if xp and server else
                'Windows XP Professional x64' if xp else
                'Windows Server 2003 x64 系列' if server else
                '旧版 Windows NT x64 安装介质（具体版本待确认）')
        add(name, x64_evidence + markers, 'x64')
    for directory, arch in [('i386', 'x86'), ('ia64', 'IA64')]:
        if directory == 'i386' and x64_detected and not any(name in files for name in ('win51ip', 'win51ic', 'win51is', 'win51ia', 'win51ib', 'win51id', 'cdrom_ip.5', 'cdrom_is.5', 'cdrom_ia.5')):
            continue
        required = [directory + '/txtsetup.sif', directory + '/setupldr.bin', directory + '/winnt32.exe']
        if not all(files.get(path, 0) > 0 for path in required):
            continue
        markers = [path for path in files if '/' not in path and (path.startswith('win51') or path in ('cdrom_ip.5', 'cdrom_is.5', 'cdrom_ia.5'))]
        names = []
        if any(path in files for path in ('win51ip', 'win51ic')):
            names.append('Windows XP')
        if any(path in files for path in ('win51is', 'win51ia', 'win51ib', 'win51id')):
            names.append('Windows Server 2003 系列')
        if any(path in files for path in ('cdrom_ip.5', 'cdrom_is.5', 'cdrom_ia.5')):
            names.append('Windows 2000 系列')
        add(' / '.join(names) if names else '旧版 Windows NT 安装介质（具体版本待确认）', required + markers, arch)
    for folder, family, prefix in [('win95', 'Windows 95', 'win95'), ('win98', 'Windows 98 / 98 SE', 'win98'), ('win9x', 'Windows Me', 'win')]:
        required = [folder + '/setup.exe', folder + '/precopy1.cab']
        cabinets = [path for path, size in files.items() if size > 0 and re.fullmatch(folder + '/' + prefix + r'_\d+\.cab', path)]
        if all(files.get(path, 0) > 0 for path in required) and cabinets:
            add(family, required + cabinets[:2])
    if not candidates:
        return None
    return {'status': 'legacy_detected', 'media_family': 'legacy', 'candidates': candidates,
            'images': [], 'integrity_verified': False, 'installation_supported': False,
            'note': '仅根据安装目录和标志文件推测，修改版或合集可能不准确；未验证文件内容、版本及可启动性。'}
