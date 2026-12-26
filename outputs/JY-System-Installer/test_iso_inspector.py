import unittest
from iso_inspector import parse_listing

def listing(kind='Udf', payload='sources\\install.wim', boot=True):
    text = f'Type = {kind}\n----------\nPath = {payload}\nSize = 123\nFolder = -\n\n'
    if boot:
        text += 'Path = sources\\boot.wim\nSize = 45\nFolder = -\n\n'
    return text

class InspectionTests(unittest.TestCase):
    def test_supported_payloads(self):
        for name in ('install.wim', 'install.esd'):
            result = parse_listing(listing(payload='sources\\' + name))
            self.assertEqual(result['payload'], 'sources/' + name)
            self.assertIsNone(result['architecture'])
            self.assertFalse(result['integrity_verified'])

    def test_reject_invalid_or_incomplete(self):
        for text in (listing(kind='zip'), listing(boot=False), listing(payload='sources\\install.swm'),
                     listing() + 'Path = sources\\install.esd\nSize = 100\n\n',
                     listing().replace('Size = 123', 'Size = 0')):
            with self.subTest(text=text), self.assertRaises(ValueError):
                parse_listing(text)

if __name__ == '__main__':
    unittest.main()
