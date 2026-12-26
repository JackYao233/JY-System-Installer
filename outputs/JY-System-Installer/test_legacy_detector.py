import unittest
from legacy_detector import detect_legacy
from iso_inspector import parse_listing

def nt(marker):
    return {'i386/txtsetup.sif': 100, 'i386/setupldr.bin': 100, 'i386/winnt32.exe': 100, marker: 10}

class LegacyTests(unittest.TestCase):
    def test_xp_x64_split_directories(self):
        for paths in [
            ['AMD64/TXTSETUP.SIF', 'I386/SETUPLDR.BIN', 'AMD64/WINNT32.EXE'],
            ['I386/TXTSETUP.SIF', 'I386/SETUPLDR.BIN', 'AMD64/WINNT32.EXE'],
            ['AMD64/TXTSETUP.SIF', 'AMD64/SETUPLDR.BIN', 'AMD64/WINNT32.EXE'],
        ]:
            files = {path: 100 for path in paths}
            files['WIN51AP'] = 10
            report = detect_legacy(files)
            self.assertEqual(len(report['candidates']), 1)
            self.assertEqual(report['candidates'][0]['name'], 'Windows XP Professional x64')
            self.assertEqual(report['candidates'][0]['architecture'], 'x64')

    def test_x64_marker_alone_does_not_change_x86_architecture(self):
        report = detect_legacy(nt('win51ap'))
        self.assertNotIn('Professional x64', report['candidates'][0]['name'])

    def test_server_x64_not_xp(self):
        files = {'amd64/txtsetup.sif': 100, 'i386/setupldr.bin': 100,
                 'amd64/winnt32.exe': 100, 'win51as': 10}
        self.assertIn('Server 2003', detect_legacy(files)['candidates'][0]['name'])

    def test_x64_incomplete_not_detected(self):
        self.assertIsNone(detect_legacy({'amd64/winnt32.exe': 100, 'win51ap': 10}))

    def test_nt_families(self):
        for marker, name in [('win51ip', 'Windows XP'), ('cdrom_ip.5', 'Windows 2000'), ('win51is', 'Windows Server 2003')]:
            report = detect_legacy(nt(marker))
            self.assertIn(name, report['candidates'][0]['name'])
            self.assertFalse(report['installation_supported'])

    def test_unknown_nt_not_guessed(self):
        self.assertIn('待确认', detect_legacy(nt('other'))['candidates'][0]['name'])

    def test_9x_families(self):
        for folder, cabinet in [('win95', 'win95_02.cab'), ('win98', 'win98_22.cab'), ('win9x', 'win_8.cab')]:
            files = {folder + '/setup.exe': 100, folder + '/precopy1.cab': 100, folder + '/' + cabinet: 100}
            self.assertIsNotNone(detect_legacy(files))

    def test_partial_is_not_media(self):
        self.assertIsNone(detect_legacy({'win51ip': 10, 'i386/txtsetup.sif': 20}))
        self.assertIsNone(detect_legacy({'win98/setup.exe': 100}))

    def test_iso_route_without_wim(self):
        listing = 'Type = Iso\n----------\n' + '\n\n'.join(f'Path = {name}\nSize = {size}\nFolder = -' for name, size in nt('win51ip').items())
        self.assertEqual(parse_listing(listing)['status'], 'legacy_detected')
