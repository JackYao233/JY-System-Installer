import tempfile
import unittest
from pathlib import Path
from planner import make_plan

class PlannerTests(unittest.TestCase):
    def test_safety_boundaries(self):
        with tempfile.TemporaryDirectory() as folder:
            iso = Path(folder) / 'fixture.iso'
            iso.write_bytes(b'synthetic fixture, not a real ISO')
            for mode, target in [('replace', 'current'), ('dual', 'other')]:
                plan = make_plan(iso, mode, target, True)
                self.assertTrue(plan['simulation_only'])
                self.assertFalse(plan['executable'])
                self.assertTrue(plan['target']['simulated'])
            for mode, target, ack in [('dual', 'current', True), ('replace', 'other', True), ('replace', 'current', False)]:
                with self.subTest(mode=mode, target=target, ack=ack):
                    with self.assertRaises(ValueError):
                        make_plan(iso, mode, target, ack)
            for payload, expected in [('sources/install.esd', '部署 install.esd（仅演示）'),
                                      ('sources/install.wim', '部署 install.wim（仅演示）')]:
                with self.subTest(payload=payload):
                    self.assertIn(expected, make_plan(iso, 'replace', 'current', True, payload=payload)['steps'])
            steps = make_plan(iso, 'replace', 'current', True)['steps']
            self.assertFalse(any('install.wim' in step for step in steps))
            iso.write_bytes(b'')
            with self.assertRaises(ValueError):
                make_plan(iso, 'replace', 'current', True)
            iso.unlink()
            with self.assertRaises(ValueError):
                make_plan(iso, 'replace', 'current', True)

if __name__ == '__main__':
    unittest.main()
