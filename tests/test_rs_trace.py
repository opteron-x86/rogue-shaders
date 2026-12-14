import csv
import io
import tempfile
import unittest
from pathlib import Path

from tools import rs_trace


def sample(n):
    return f'F\t{n}\t{n*16667}\t16.667\t1\t46\t12\t1\t5\t5\t0\t7\t8\t9\t0.6\tready\t3\t6\n'


class TraceTest(unittest.TestCase):
    def test_delayed_repeated_and_missing(self):
        lines = 'RS1\t1\n' + sample(4) + sample(5) + sample(6)
        lines += 'P\t4\tA::One\t1\t.1\t2\t3\nP\t4\tA::One\t2\t.2\t4\t5\n'
        lines += 'P\t4\tA::Two\t1\t.1\t2\t1\nR\t4\t3\nR\t5\t0\nR\t6\t1\n'
        fs = list(rs_trace.frames(io.BytesIO(lines.encode())))
        self.assertEqual([f.valid for f in fs], [True, True, False])
        self.assertEqual(fs[0].passes['A::One'][2:], (6, 8))
        self.assertEqual(fs[0].grouped()['A'][0], 4)
        self.assertEqual(next(rs_trace.costs(fs))[:4], ('A', 1, 2, 4))
        self.assertEqual(fs[0].reuse, 'ready')
        self.assertEqual(fs[0].skipped, 6)

    def test_cpu_stages_precede_frame_and_survive_unresolved_queries(self):
        lines = 'C\t1\tLOD.Trees\t1.234\nC\t1\tLOD.Trees\t2.345\n' + sample(1) + sample(2)
        lines += 'C\t3\tExtra\t7\n'
        fs = list(rs_trace.frames(io.BytesIO(lines.encode())))
        self.assertEqual(len(fs), 2)
        self.assertFalse(fs[0].valid)
        self.assertEqual(fs[0].stages, [('LOD.Trees', 1.234), ('LOD.Trees', 2.345)])
        self.assertFalse(fs[1].stages)

    def test_metering_keeps_both_clock_domains(self):
        lines = 'E\t1\t110\t108\t0.0125\n' + sample(1) + sample(2)
        fs = list(rs_trace.frames(io.BytesIO(lines.encode())))
        self.assertEqual(fs[0].exposure, (110, 108, 0.0125))
        self.assertFalse(fs[1].exposure)

    def test_residency_is_local_to_submit_frame(self):
        lines = 'L\t1\t4\t8\t23\t18\t2\t3\t11\t0\t0\t0\t10\t1\n' + sample(1) + sample(2)
        fs = list(rs_trace.frames(io.BytesIO(lines.encode())))
        self.assertEqual(fs[0].residency, (4, 8, 23, 18, 2, 3, 11, 0, 0, 0, 10, 1))
        self.assertEqual(fs[1].residency, ())

    def test_static_batches_keep_large_hash_and_only_apply_to_one_frame(self):
        line = 'B\t1\t38\t4\t7\t10\t8\t2\t32\t5\t93.5\t12000\t1.5\t12446277192145866002\n'
        fs = list(rs_trace.frames(io.BytesIO((line + sample(1) + sample(2)).encode())))
        self.assertEqual(fs[0].batches, (38, 4, 7, 10, 8, 2, 32, 5, 93.5, 12000, 1.5, 12446277192145866002, None))
        self.assertFalse(fs[1].batches)

    def test_empty_models_are_distinct_from_zero_tier_draws(self):
        line = 'B\t1\t38\t4\t7\t10\t8\t2\t32\t5\t93.5\t12000\t1.5\t51982\t106\n'
        first, second = rs_trace.frames(io.BytesIO((line + sample(1) + sample(2)).encode()))
        self.assertEqual(first.batches[-2:], (51982, 106))
        self.assertFalse(second.batches)

    def test_invalid_frames_retained_in_export(self):
        lines = 'RS1\t1\n' + sample(1) + sample(2) + sample(3)
        lines += 'P\t1\tA\t1\t2\t3\t4\nR\t1\t-2\nR\t2\t-1\nP\t3\tB'
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = root / 'test.tsv'
            path.write_bytes(lines.encode())
            rs_trace.export(path, root)
            with (root/'frames.csv').open() as f:
                rows = list(csv.DictReader(f))
            self.assertEqual([int(r['expected']) for r in rows], [-2, -1, -3])
            self.assertTrue(all(r['valid'] == '0' for r in rows))
            self.assertEqual(len((root/'passes.csv').read_text().splitlines()), 1)

    def test_ring_reuse_and_orphaned_tail(self):
        lines = 'P\t0\tA\t1\t1\t1\t1\n' + ''.join(sample(n) for n in range(1, 150))
        lines += 'R\t148\t0\nF\t150'
        fs = list(rs_trace.frames(io.BytesIO(lines.encode())))
        self.assertEqual([f.number for f in fs], list(range(1, 150)))
        self.assertEqual([f.number for f in fs if f.valid], [148])


if __name__ == '__main__':
    unittest.main()
