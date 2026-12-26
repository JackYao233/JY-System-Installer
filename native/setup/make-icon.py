"""把带透明背景的 PNG 做成两个图标：jy.ico（文件、桌面、光盘）和 jy-window.ico（标题栏、任务栏）。

用法：python make-icon.py [图片.png] [图标.ico] [小图.png]
默认读项目里的 icon/icon.png 和 icon/小图标 32.png，写到旁边的 jy.ico 和 jy-window.ico。
成功标志：显示「完成：<图标的路径>」。

jy.ico：32 及以下的尺寸用小图，40 以上用大图。jy-window.ico：全部用小图，因为屏幕缩放较大时，
任务栏会取 40 到 64 的尺寸。没有小图就全部用大图。小图最好正好 32×32，或者 128 以上；
导出时多出的一两圈像素（33 到 36）会四边均匀裁掉，这样 32 的图标和画的一模一样，不会缩糊。

不是正方形的图会居中放进透明的方形画布，不裁切也不拉伸。只用 Python 自带的模块。
256 以下的尺寸存成普通位图：小尺寸用 PNG 时，窗口和任务栏显示的是系统默认图标。
"""
import struct
import sys
import zlib
from pathlib import Path

SIZES = (16, 20, 24, 32, 40, 48, 64, 256)
WINDOW_SIZES = SIZES[:-1]
SMALL = 32   # jy.ico 里这个尺寸及以下用小图


def read_png(path):
    """返回 (宽, 高, 每行的 RGBA 字节)。只支持 8 位 RGBA，也就是带透明通道的普通 PNG。"""
    data = Path(path).read_bytes()
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise SystemExit(f'不是 PNG：{path}')
    pos, packed = 8, b''
    while pos < len(data):
        length, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b'IHDR':
            width, height, depth, colour, _, _, interlace = struct.unpack('>IIBBBBB', body)
            if (depth, colour, interlace) != (8, 6, 0):
                raise SystemExit('请导出为 8 位、带透明通道（RGBA）、不隔行的 PNG')
        elif kind == b'IDAT':
            packed += body
    raw, stride, before, rows = zlib.decompress(packed), width * 4, bytearray(width * 4), []
    for y in range(height):
        start = y * (stride + 1)
        method, row = raw[start], bytearray(raw[start + 1:start + 1 + stride])
        for x in range(stride):
            left, up, corner = (row[x - 4] if x > 3 else 0), before[x], (before[x - 4] if x > 3 else 0)
            if method == 1:
                add = left
            elif method == 2:
                add = up
            elif method == 3:
                add = (left + up) // 2
            elif method == 4:
                guess = left + up - corner
                a, b, c = abs(guess - left), abs(guess - up), abs(guess - corner)
                add = left if a <= b and a <= c else up if b <= c else corner
            else:
                add = 0
            row[x] = (row[x] + add) & 255
        rows.append(row)
        before = row
    return width, height, rows


def shrink_line(line, size):
    """按面积平均，把一行像素（预乘过透明度的四个数）缩到 size 个。"""
    step, out = len(line) / size, []
    for i in range(size):
        first, last = i * step, (i + 1) * step
        total, x = [0.0] * 4, int(first)
        while x < last - 1e-9:
            part = min(x + 1, last) - max(x, first)
            for c in range(4):
                total[c] += line[x][c] * part
            x += 1
        out.append([v / step for v in total])
    return out


def scaled(square, size):
    half = [shrink_line(row, size) for row in square]                      # 先横向
    columns = [shrink_line([row[x] for row in half], size) for x in range(size)]   # 再纵向
    rows = []
    for y in range(size):
        row = bytearray()
        for x in range(size):
            r, g, b, a = columns[x][y]
            row += bytes(min(255, round(v * 255 / a)) for v in (r, g, b)) + bytes([round(a)]) if a > 0.5 else bytes(4)
        rows.append(row)
    return rows


def as_png(rows, size):
    def chunk(kind, body):
        return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', size, size, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(b''.join(b'\0' + bytes(r) for r in rows), 9)) + chunk(b'IEND', b''))


def as_bitmap(rows, size):
    pixels = b''.join(bytes((r[4 * x + 2], r[4 * x + 1], r[4 * x], r[4 * x + 3])) for r in reversed(rows) for x in range(size))
    width = (size + 31) // 32 * 4
    mask = b''.join(int(''.join('0' if r[4 * x + 3] else '1' for x in range(size)).ljust(width * 8, '0'), 2).to_bytes(width, 'big')
                    for r in reversed(rows))
    return struct.pack('<IiiHHIIiiII', 40, size, size * 2, 1, 32, 0, len(pixels) + len(mask), 0, 0, 0, 0) + pixels + mask


def trimmed(width, height, rows):
    """比 32×32 多出一两圈的小图，从四边裁到正好 32×32。"""
    if not (SMALL <= width <= SMALL + 4 and SMALL <= height <= SMALL + 4):
        return width, height, rows
    left, top = (width - SMALL) // 2, (height - SMALL) // 2
    return SMALL, SMALL, [row[4 * left:4 * (left + SMALL)] for row in rows[top:top + SMALL]]


def as_square(width, height, rows):
    """居中放进透明的正方形，颜色预乘透明度。"""
    side = max(width, height)
    left, top, empty = (side - width) // 2, (side - height) // 2, [0, 0, 0, 0]
    square = [[empty] * side for _ in range(side)]
    for y, row in enumerate(rows):
        for x in range(width):
            r, g, b, a = row[4 * x:4 * x + 4]
            if a:
                square[top + y][left + x] = [r * a / 255, g * a / 255, b * a / 255, a]
    return square


def save(pictures, target):
    offset, header, body = 6 + 16 * len(pictures), struct.pack('<HHH', 0, 1, len(pictures)), b''
    for size, pixels in pictures.items():
        image = as_png(pixels, size) if size == 256 else as_bitmap(pixels, size)
        header += struct.pack('<BBBBHHII', size % 256, size % 256, 0, 0, 1, 32, len(image), offset + len(body))
        body += image
    Path(target).write_bytes(header + body)


def main(source, target, small_source):
    width, height, rows = read_png(source)
    large = small = as_square(width, height, rows)
    if small_source:
        small = as_square(*trimmed(*read_png(small_source)))
    window = Path(target).with_name(Path(target).stem + '-window.ico')
    save({size: scaled(small if size <= SMALL else large, size) for size in SIZES}, target)
    save({size: scaled(small, size) for size in WINDOW_SIZES}, window)
    print(f'大图：{source}（{width}×{height}）')
    print(f'小图：{small_source}' if small_source else '小图：没有，全部用大图')
    print(f'完成：{target} 和 {window.name}')


if __name__ == '__main__':
    here = Path(__file__).resolve().parent
    pictures = here.parent.parent / 'icon'
    given = sys.argv[1:]
    small_picture = pictures / '小图标 32.png'
    if len(given) > 2:
        small_picture = Path(given[2])
    elif given or not small_picture.exists():
        small_picture = None   # 自己指定了大图，就不混用项目里的小图
    main(given[0] if given else pictures / 'icon.png', given[1] if len(given) > 1 else here / 'jy.ico', small_picture)
