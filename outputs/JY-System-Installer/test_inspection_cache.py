from pathlib import Path
import tempfile
import unittest
from inspection_cache import InspectionCache
from preflight import check_plan, GIB

class CacheAndSelectionTests(unittest.TestCase):
    def test_cache_changes_force_and_copy(self):
        calls = []
        cache = InspectionCache(lambda path: calls.append(path) or {'images': [1]})
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / 'fixture.iso'
            path.write_bytes(b'fixture')
            report, reused, identity = cache.read(path)
            self.assertFalse(reused)
            self.assertEqual(identity[3], len(b'fixture'))
            report['images'].clear()
            report, reused, _ = cache.read(path)
            self.assertTrue(reused)
            self.assertEqual(report['images'], [1])
            self.assertEqual(len(calls), 1)
            self.assertFalse(cache.read(path, force=True)[1])
            path.write_bytes(b'changed fixture')
            self.assertFalse(cache.read(path)[1])
            path.unlink()
            with self.assertRaises(OSError):
                cache.read(path)

    def test_multiversion_checks_selected_image_only(self):
        plan = {'target': {'capacity_gib': 40}, 'iso_inspection': {
            'images': [{'index': 1, 'architecture': 'x86', 'expanded_bytes': 20 * GIB},
                       {'index': 2, 'architecture': 'x64', 'expanded_bytes': 30 * GIB}],
            'boot_files': ['efi/boot/bootx64.efi']}}
        self.assertFalse(check_plan(plan, 'uefi64')['passed'])
        plan['selected_image_index'] = 2
        self.assertTrue(check_plan(plan, 'uefi64')['passed'])
        self.assertEqual(check_plan(plan, 'uefi64')['required_target_gib'], 40)
        plan['selected_image_index'] = 1
        self.assertFalse(check_plan(plan, 'uefi64')['passed'])
        plan['selected_image_index'] = 99
        self.assertFalse(check_plan(plan, 'uefi64')['passed'])
