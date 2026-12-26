"""Read ISO directory metadata only; never mount or execute image contents."""
from pathlib import Path
import os
import shutil
import subprocess
import threading
from wim_metadata import read_metadata
from legacy_detector import detect_legacy


def parse_listing(text):
    header, marker, body = text.partition('----------')
    if not marker or not any(line.strip() in ('Type = Udf', 'Type = Iso') for line in header.splitlines()):
        raise ValueError('文件不是可识别的 ISO/UDF 镜像。')
    files = {}
    record = {}
    def flush():
        if 'Path' in record and record.get('Folder') != '+':
            name = record['Path'].replace('\\', '/').lower()
            try:
                size = int(record.get('Size', '0'))
            except ValueError:
                raise ValueError('镜像目录中的文件大小无效。')
            if name in files:
                raise ValueError('镜像包含重复路径，暂不支持。')
            files[name] = size
        record.clear()
    for line in body.splitlines():
        if not line.strip():
            flush()
        elif ' = ' in line:
            key, value = line.split(' = ', 1)
            record[key] = value
    flush()
    payloads = [name for name in ('sources/install.wim', 'sources/install.esd') if files.get(name, 0) > 0]
    if not payloads:
        legacy = detect_legacy(files)
        if legacy:
            return legacy
    if len(payloads) != 1:
        raise ValueError('需要唯一且非空的 install.wim 或 install.esd；分卷镜像暂不支持。')
    if files.get('sources/boot.wim', 0) <= 0:
        raise ValueError('镜像缺少非空的 sources/boot.wim。')
    boot_files = [name for name in ('efi/boot/bootx64.efi', 'efi/boot/bootia32.efi', 'boot/etfsboot.com') if files.get(name, 0) > 0]
    return {'status': 'structure_checked', 'payload': payloads[0],
            'payload_bytes': files[payloads[0]], 'boot_wim_bytes': files['sources/boot.wim'],
            'boot_files': boot_files, 'os_version': None, 'architecture': None,
            'image_index': None, 'integrity_verified': False,
            'note': '仅验证目录结构；启动文件不能证明安装镜像架构，未验证完整性或可启动性。'}


def inspect_iso(iso):
    path = Path(iso).resolve()
    if path.suffix.lower() != '.iso' or not path.is_file():
        raise ValueError('请选择存在的 ISO 文件。')
    executable = Path(os.environ.get('ProgramFiles', r'C:\Program Files')) / '7-Zip' / '7z.exe'
    tool = str(executable) if executable.is_file() else shutil.which('7z')
    if not tool:
        raise ValueError('未找到 7-Zip，无法读取镜像目录。请安装后重试。')
    before = path.stat()
    try:
        result = subprocess.run([tool, 'l', '-slt', '-sccUTF-8', '--', str(path)],
                                capture_output=True, encoding='utf-8', errors='replace',
                                timeout=90, creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    except subprocess.TimeoutExpired:
        raise ValueError('读取镜像超时，请检查磁盘连接后重试。')
    if result.returncode != 0:
        raise ValueError('镜像目录读取失败，文件可能损坏或无法访问。')
    inspection = parse_listing(result.stdout)
    if inspection.get('media_family') == 'legacy':
        after = path.stat()
        if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns):
            raise ValueError('检查期间镜像发生变化，请重试。')
        return inspection
    # 7-Zip outputs the named archive member to a pipe, never to a disk path.
    process = subprocess.Popen([tool, 'x', '-so', '-y', str(path), inspection['payload'].replace('/', '\\')],
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                               creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    timed_out = threading.Event()
    def expire():
        timed_out.set()
        if process.poll() is None:
            process.kill()
    timer = threading.Timer(180, expire)
    timer.start()
    try:
        inspection['images'] = read_metadata(process.stdout, inspection['payload_bytes'])
    finally:
        timer.cancel()
        if process.poll() is None:
            process.kill()
        process.stdout.close()
        process.wait()
    if timed_out.is_set():
        raise ValueError('读取 WIM 元数据超时，请检查磁盘连接后重试。')
    inspection['status'] = 'metadata_read'
    inspection['note'] = '已读取 WIM 自述元数据；未验证文件完整性、系统实际内容或可启动性。'
    if len(inspection['images']) == 1:
        item = inspection['images'][0]
        inspection.update(os_version=item['version'], architecture=item['architecture'], image_index=item['index'])
    after = path.stat()
    if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns):
        raise ValueError('检查期间镜像发生变化，请重试。')
    return inspection
