import io
import struct
import unittest
from wim_metadata import read_metadata, parse_xml

XML = '<WIM><IMAGE INDEX="1"><NAME>Sample</NAME><TOTALBYTES>1000</TOTALBYTES><WINDOWS><ARCH>9</ARCH><VERSION><MAJOR>10</MAJOR><MINOR>0</MINOR><BUILD>123</BUILD><SPBUILD>1</SPBUILD></VERSION></WINDOWS></IMAGE></WIM>'

def fixture():
    xml = XML.encode('utf-16')
    header = bytearray(208)
    header[:8] = b'MSWIM\0\0\0'
    struct.pack_into('<II', header, 8, 208, 0x10d00)
    struct.pack_into('<HHI', header, 40, 1, 1, 1)
    struct.pack_into('<QQQ', header, 72, len(xml), 256, len(xml))
    return header + bytes(48) + xml

class MetadataTests(unittest.TestCase):
    def test_stream(self):
        data = fixture()
        item = read_metadata(io.BytesIO(data), len(data))[0]
        self.assertEqual((item['index'], item['architecture'], item['version']), (1, 'x64', '10.0.123.1'))

    def test_bad_bounds_and_truncation(self):
        data = fixture()
        with self.assertRaises(ValueError):
            read_metadata(io.BytesIO(data[:-10]), len(data))
        struct.pack_into('<Q', data, 80, 2**63)
        with self.assertRaises(ValueError):
            read_metadata(io.BytesIO(data), len(data))

    def test_xml_validation(self):
        for xml, count in [(XML, 2), (XML.replace('INDEX="1"', 'INDEX="0"'), 1), ('<!DOCTYPE WIM>' + XML, 1)]:
            with self.assertRaises(ValueError):
                parse_xml(xml.encode('utf-16'), count)

if __name__ == '__main__':
    unittest.main()
