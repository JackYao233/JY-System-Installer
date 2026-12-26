"""Inspection is separated from planning; stale results and stale confirmations are dropped."""
from pathlib import Path
import os
import tempfile
import unittest
from inspection_cache import file_identity
from preflight import GIB
from report_text import describe_inspection, describe_plan
from session import Session

BOOT = ['efi/boot/bootx64.efi', 'boot/etfsboot.com']


def wim_report(images, payload='sources/install.wim'):
    return {'status': 'metadata_read', 'payload': payload, 'payload_bytes': 5 * GIB,
            'boot_wim_bytes': GIB, 'boot_files': list(BOOT), 'integrity_verified': False,
            'note': '合成测试数据。', 'images': images}


def image(index, arch='x64', name=None):
    return {'index': index, 'name': name or f'测试版本 {index}', 'architecture': arch,
            'version': '10.0.26200.1', 'edition': 'Professional', 'expanded_bytes': 20 * GIB}


LEGACY = {'status': 'legacy_detected', 'media_family': 'legacy', 'images': [],
          'candidates': [{'name': 'Windows XP Professional x64', 'evidence': ['amd64/txtsetup.sif'],
                          'architecture': 'x64', 'confidence': 'heuristic'}],
          'integrity_verified': False, 'installation_supported': False, 'note': '合成测试数据。'}


class SessionTests(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        self.iso_a = self.fixture('a.iso')
        self.iso_b = self.fixture('b.iso')
        self.session = Session()

    def fixture(self, name):
        path = Path(self.folder.name) / name
        path.write_bytes(b'synthetic fixture, not a real ISO: ' + name.encode())
        return str(path)

    def inspect(self, iso, report, reused=False):
        token = self.session.begin_inspection(iso)
        self.assertTrue(self.session.finish_inspection(token, report, reused, file_identity(iso)))
        return token

    def plan(self, mode='replace', target='current'):
        return self.session.build_plan(mode, target, 'esp', 'uefi64')

    def test_viewing_needs_no_confirmation(self):
        self.inspect(self.iso_a, wim_report([image(1)]))
        self.assertFalse(self.session.acknowledged)
        self.assertEqual(self.session.selected_index, 1)
        report = self.session.export_data()
        self.assertEqual(report['report_type'], 'inspection')
        self.assertIs(report['simulation_only'], True)
        self.assertIs(report['executable'], False)
        text = describe_inspection(self.session.inspection, iso=self.iso_a, iso_bytes=10,
                                   selected_index=1, reused=False)
        self.assertIn('未生成安装计划', text)

    def test_plan_still_requires_confirmation(self):
        self.inspect(self.iso_a, wim_report([image(1)]))
        with self.assertRaises(ValueError):
            self.plan()
        self.session.acknowledge(True)
        plan = self.plan()
        self.assertEqual(plan['report_type'], 'simulation_plan')
        self.assertIs(plan['simulation_only'], True)
        self.assertIs(plan['executable'], False)
        self.assertEqual(plan['selected_image_index'], 1)
        self.assertIn('索引 1', describe_plan(plan))
        self.assertEqual(self.session.export_data()['report_type'], 'simulation_plan')

    def test_plan_uses_actual_payload(self):
        self.inspect(self.iso_a, wim_report([image(1)], payload='sources/install.esd'))
        self.session.acknowledge(True)
        steps = self.plan()['steps']
        self.assertIn('部署 install.esd（仅演示）', steps)
        self.assertFalse(any('install.wim' in step for step in steps))

    def test_legacy_stops_at_report(self):
        self.inspect(self.iso_a, LEGACY)
        self.assertTrue(self.session.is_legacy)
        self.assertIsNotNone(self.session.plan_blocker())
        self.session.acknowledge(True)
        with self.assertRaises(ValueError):
            self.plan()
        self.assertEqual(self.session.export_data()['report_type'], 'inspection')

    def test_multi_index_selection_and_refresh(self):
        report = wim_report([image(1, 'x86'), image(2)])
        self.inspect(self.iso_a, report)
        self.assertIsNone(self.session.selected_index)
        self.assertIsNotNone(self.session.plan_blocker())
        with self.assertRaises(ValueError):
            self.session.select_index(99)
        self.session.select_index(2)
        self.assertIsNone(self.session.plan_blocker())
        # Reused (unchanged file) keeps the explicit choice.
        self.inspect(self.iso_a, report, reused=True)
        self.assertEqual(self.session.selected_index, 2)
        # A fresh read must not inherit it.
        self.inspect(self.iso_a, report, reused=False)
        self.assertIsNone(self.session.selected_index)
        # Reused result where the old choice no longer exists.
        self.session.select_index(2)
        self.inspect(self.iso_a, wim_report([image(1), image(3)]), reused=True)
        self.assertIsNone(self.session.selected_index)

    def test_late_result_after_switching_iso_is_dropped(self):
        old = self.session.begin_inspection(self.iso_a)
        self.session.set_iso(self.iso_b)
        self.assertFalse(self.session.busy)
        self.assertFalse(self.session.finish_inspection(old, wim_report([image(1)]), False, file_identity(self.iso_a)))
        self.assertIsNone(self.session.inspection)
        new = self.session.begin_inspection(self.iso_b)
        self.assertFalse(self.session.fail_inspection(old, 'late error'))
        self.assertIsNone(self.session.error)
        self.assertTrue(self.session.finish_inspection(new, wim_report([image(7)]), False, file_identity(self.iso_b)))
        self.assertEqual(self.session.image_indices, [7])
        # An even later result for A still cannot overwrite B.
        self.assertFalse(self.session.finish_inspection(old, wim_report([image(1)]), False, file_identity(self.iso_a)))
        self.assertEqual(self.session.image_indices, [7])

    def test_late_result_of_superseded_read_is_dropped(self):
        first = self.session.begin_inspection(self.iso_a)
        second = self.session.begin_inspection(self.iso_a)
        self.assertFalse(self.session.finish_inspection(first, wim_report([image(1)]), False, file_identity(self.iso_a)))
        self.assertTrue(self.session.busy)
        self.assertTrue(self.session.finish_inspection(second, wim_report([image(2)]), False, file_identity(self.iso_a)))
        self.assertEqual(self.session.image_indices, [2])

    def test_key_changes_revoke_confirmation(self):
        actions = {
            'options': lambda: self.session.options_changed(),
            'index': lambda: self.session.select_index(1),
            'reread': lambda: self.inspect(self.iso_a, wim_report([image(1), image(2)])),
            'iso': lambda: self.session.set_iso(self.iso_b),
        }
        for name, action in actions.items():
            with self.subTest(change=name):
                self.session = Session()
                self.inspect(self.iso_a, wim_report([image(1), image(2)]))
                self.session.select_index(2)
                self.session.acknowledge(True)
                self.plan()
                action()
                self.assertFalse(self.session.acknowledged)
                self.assertIsNone(self.session.plan)

    def test_same_index_does_not_revoke(self):
        self.inspect(self.iso_a, wim_report([image(1), image(2)]))
        self.session.select_index(2)
        self.session.acknowledge(True)
        self.session.select_index(2)
        self.assertTrue(self.session.acknowledged)

    def test_file_changed_after_inspection_blocks_plan(self):
        self.inspect(self.iso_a, wim_report([image(1)]))
        self.session.acknowledge(True)
        Path(self.iso_a).write_bytes(b'changed after inspection')
        stat = os.stat(self.iso_a)
        os.utime(self.iso_a, ns=(stat.st_atime_ns, stat.st_mtime_ns + 1_000_000_000))
        with self.assertRaises(ValueError):
            self.plan()
        self.assertIsNone(self.session.inspection)
        self.assertFalse(self.session.acknowledged)

    def test_export_refuses_without_simulation_marks(self):
        self.inspect(self.iso_a, wim_report([image(1)]))
        self.session.acknowledge(True)
        self.plan()
        self.session.plan['executable'] = True
        with self.assertRaises(ValueError):
            self.session.export_data()


if __name__ == '__main__':
    unittest.main()
