"""Read bounded WIM XML metadata from a forward-only stream."""
import struct
import xml.etree.ElementTree as ET

MAX_XML = 4 * 1024 * 1024

def read_exact(stream, size):
    data = bytearray()
    while len(data) < size:
        chunk = stream.read(min(size - len(data), 1024 * 1024))
        if not chunk:
            raise ValueError('WIM 数据提前结束。')
        data.extend(chunk)
    return bytes(data)

def read_metadata(stream, payload_size):
    header = read_exact(stream, 208)
    if header[:8] != b'MSWIM\0\0\0' or struct.unpack_from('<I', header, 8)[0] != 208:
        raise ValueError('不支持的 WIM 文件头。')
    if struct.unpack_from('<I', header, 12)[0] not in (0x10d00, 0xe00):
        raise ValueError('不支持的 WIM 格式版本。')
    if struct.unpack_from('<HH', header, 40) != (1, 1):
        raise ValueError('暂不支持分卷 WIM。')
    count = struct.unpack_from('<I', header, 44)[0]
    packed, offset, original = struct.unpack_from('<QQQ', header, 72)
    size, flags = packed & ((1 << 56) - 1), packed >> 56
    if flags & ~2 or size != original:
        raise ValueError('暂不支持此 XML 资源编码。')
    if not 0 < size <= MAX_XML or offset < 208 or offset + size > payload_size or not 0 < count <= 256:
        raise ValueError('WIM 元数据范围无效。')
    remaining = offset - 208
    while remaining:
        chunk = stream.read(min(remaining, 1024 * 1024))
        if not chunk:
            raise ValueError('WIM 数据提前结束。')
        remaining -= len(chunk)
    return parse_xml(read_exact(stream, size), count)

def parse_xml(data, count):
    try:
        text = data.decode('utf-16')
        if '<!DOCTYPE' in text.upper() or '<!ENTITY' in text.upper():
            raise ValueError('不允许 XML 实体或 DTD。')
        root = ET.fromstring(text)
        nodes = root.findall('IMAGE')
        if root.tag != 'WIM' or len(nodes) != count:
            raise ValueError('WIM 镜像数量与元数据不一致。')
        images = []
        seen = set()
        for node in nodes:
            index = int(node.attrib['INDEX'])
            if index in seen or not 1 <= index <= count:
                raise ValueError('镜像索引无效或重复。')
            seen.add(index)
            architecture = {'0': 'x86', '9': 'x64', '12': 'ARM64'}.get(node.findtext('WINDOWS/ARCH'), '未知')
            version = [node.findtext('WINDOWS/VERSION/' + key) for key in ('MAJOR', 'MINOR', 'BUILD', 'SPBUILD')]
            total = node.findtext('TOTALBYTES')
            if total is not None and (not total.isdigit() or int(total) <= 0):
                raise ValueError('镜像展开大小无效。')
            images.append({'index': index, 'name': node.findtext('NAME') or '未命名镜像',
                           'architecture': architecture,
                           'version': '.'.join(version) if all(version) else None,
                           'edition': node.findtext('WINDOWS/EDITIONID'),
                           'expanded_bytes': int(total) if total else None})
        return images
    except (ET.ParseError, UnicodeError, KeyError, TypeError) as error:
        raise ValueError('WIM XML 元数据无效。') from error
