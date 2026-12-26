import copy
import unittest
from preflight import check_plan, GIB

def plan():
    return {'target': {'capacity_gib': 40, 'free_gib': 1}, 'iso_inspection': {
        'images': [{'architecture': 'x64', 'expanded_bytes': 30 * GIB}],
        'boot_files': ['efi/boot/bootx64.efi', 'boot/etfsboot.com']}}

class PreflightTests(unittest.TestCase):
    def test_exact_capacity_and_clear_semantics(self):
        result = check_plan(plan(), 'uefi64')
        self.assertTrue(result['passed'])
        self.assertEqual(result['required_target_gib'], 40)

    def test_capacity_below_threshold(self):
        data = plan()
        data['target']['capacity_gib'] = 39
        self.assertFalse(check_plan(data, 'uefi64')['passed'])

    def test_architecture_and_firmware(self):
        self.assertFalse(check_plan(plan(), 'uefi32')['passed'])
        self.assertTrue(check_plan(plan(), 'bios64')['passed'])
        data = plan()
        data['iso_inspection']['images'][0]['architecture'] = 'x86'
        self.assertFalse(check_plan(data, 'uefi64')['passed'])
        data['iso_inspection']['boot_files'].append('efi/boot/bootia32.efi')
        self.assertTrue(check_plan(data, 'uefi32')['passed'])

    def test_unknown_and_ambiguous_metadata(self):
        for field, value in [('expanded_bytes', None), ('architecture', '未知')]:
            data = plan()
            data['iso_inspection']['images'][0][field] = value
            self.assertFalse(check_plan(data, 'uefi64')['passed'])
        data = plan()
        data['iso_inspection']['images'] *= 2
        self.assertFalse(check_plan(data, 'uefi64')['passed'])

    def test_missing_boot_file(self):
        data = plan()
        data['iso_inspection']['boot_files'] = []
        self.assertFalse(check_plan(data, 'uefi64')['passed'])
