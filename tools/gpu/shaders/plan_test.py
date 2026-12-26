"""A corpus line changes only its program's semantic unit: every other unit keeps its bytes, so Bazel keeps its compile."""

import os
import unittest
from pathlib import Path

from tools.gpu.shaders import plan, units

SPEC = units.DomainSpec.from_json(Path(os.environ['SEED_DOMAINS_SPEC']))
LIB = '/System/Library/Frameworks/QuartzCore.framework/default.metallib'


def _render(vertex: str, fragment: str, target: str = 'samples=1 topo=0 ds=0/0 c0=80:0:0:1:0:0:1:0:0') -> str:
    return f'R ok=1 label=- {target} | v {vertex} lib={LIB} | f {fragment} lib={LIB} | '


CORPUS = [_render(f'v{i}', f'f{i}') for i in range(40)] + [
    f'S ok=1 lib={LIB} name=f{i} k=#0:53:0{i % 2} | ' for i in range(20)
]


def _planned(corpus: list[str], **kwargs) -> dict[str, list[str]]:
    return plan.plan_units(plan.lines_for('corpus', corpus, {}), SPEC, **kwargs)[0]


class BucketTest(unittest.TestCase):
    def test_an_appended_line_rewrites_only_its_programs_unit(self):
        before = _planned(CORPUS)
        line = _render('v3', 'f3', 'samples=4 topo=0 ds=0/0 c0=80:0:0:1:0:0:1:0:0')
        after = _planned([*CORPUS, line])
        changed = [name for name in before if before[name] != after[name]]
        self.assertEqual(len(changed), 1)
        self.assertTrue(changed[0].startswith('qc_'))
        self.assertIn(line, after[changed[0]])
        self.assertIn(_render('v3', 'f3'), after[changed[0]], 'a program keeps its pipelines in one unit')

    def test_the_order_of_the_corpus_does_not_move_lines_between_units(self):
        before = _planned(CORPUS)
        after = _planned(list(reversed(CORPUS)))
        self.assertEqual({k: sorted(v) for k, v in before.items()}, {k: sorted(v) for k, v in after.items()})

    def test_a_repeated_line_is_made_once(self):
        self.assertEqual(_planned(CORPUS), _planned([*CORPUS, CORPUS[0], CORPUS[-1]]))

    def test_linked_function_variants_are_not_deduplicated(self):
        lines = [
            _render('v', 'f') + f'{tag} helper{i} lib={LIB} | ' for tag in ('vl', 'vp', 'fl', 'fp') for i in range(2)
        ]
        planned = _planned(lines)
        self.assertEqual(
            sorted(line for bucket in planned.values() for line in bucket if line != plan.DERIVED), sorted(lines)
        )
        self.assertEqual(len({plan._program(line) for line in lines}), len(lines))

    def test_specialized_entry_names_are_part_of_the_key(self):
        lines = [_render('v', 'f as=' + name) for name in ('first', 'second')]
        self.assertEqual(sum(len(b) - 1 for b in _planned(lines).values()), 2)
        self.assertNotEqual(plan._program(lines[0]), plan._program(lines[1]))

    def test_specialization_records_keep_their_entry_name(self):
        lines = [f'S ok=1 lib={LIB} name=f k=#0:53:01 as={name} | ' for name in ('first', 'second')]
        self.assertEqual(sum(len(b) - 1 for b in _planned(lines).values()), 2)
        self.assertNotEqual(plan._program(lines[0]), plan._program(lines[1]))

    def test_an_apps_lines_go_to_the_apps_units_and_move_no_other_line(self):
        app = '/Applications/SwitchFixture.app/default.metallib'
        lines = [
            f'R ok=1 label=- samples=1 topo=0 ds=0/0 c0=80:0:0:1:0:0:1:0:0 | v va lib={app} | f fa lib={app} | ',
            f'C ok=1 form=f opt=0 | k probe lib={app} | ',
        ]
        without = _planned(CORPUS)
        with_apps = _planned([*CORPUS, *lines])
        for name, bucket in without.items():
            if not name.startswith('apps_'):
                self.assertEqual(with_apps[name], bucket)
        app_lines = [
            line
            for name, bucket in with_apps.items()
            if name.startswith('apps_')
            for line in bucket
            if line != plan.DERIVED
        ]
        self.assertEqual(sorted(app_lines), sorted(lines))

    def test_compute_linked_functions_are_part_of_the_key(self):
        lines = [
            f'C ok=1 form=d opt=0 | k kernel lib={LIB} | {tag} helper{i} lib={LIB} | '
            for tag in ('l', 'p')
            for i in range(2)
        ]
        self.assertEqual(sum(len(b) - 1 for b in _planned(lines).values()), 4)
        self.assertEqual(len({plan._program(line) for line in lines}), 4)

    def test_embedded_kernels_go_to_dedicated_unit_without_moving_base(self):
        sha = 'a' * 64
        embedded_line = f'C ok=1 form=d opt=0 | k amx_gemm lib=data:{sha} | '
        without = _planned(CORPUS)
        with_emb = _planned([*CORPUS, embedded_line], embedded_shas={sha})
        for name, bucket in without.items():
            if name != 'embedded':
                self.assertEqual(with_emb[name], bucket)
        self.assertEqual(with_emb['embedded'], [embedded_line, plan.DERIVED])

    def test_root_sha_data_line_routes_to_owning_framework_domain(self):
        sha = 'b' * 64
        vk_line = f'R ok=1 label=- samples=1 topo=0 ds=0/0 c0=80:0:0:1:0:0:1:0:0 | v cv lib=data:{sha} | f cf lib=data:{sha} | '
        planned = _planned([vk_line], root_sha_to_domain={sha: 'vectorkit'})
        vk_lines = [
            line for name, b in planned.items() if name.startswith('vectorkit_') for line in b if line != plan.DERIVED
        ]
        self.assertEqual(vk_lines, [vk_line])

    def test_filter_corpus_drops_other_os_builds_and_unstaged_data(self):
        staged = 'c' * 64
        missing = 'd' * 64
        lines = [
            f'R ok=1 label=- os=21H461 samples=1 topo=0 ds=0/0 c0=80:0:0:1:0:0:1:0:0 | v a lib={LIB} | f b lib={LIB} | ',
            f'R ok=1 label=- os=21H461,24B119 samples=1 topo=0 ds=0/0 c0=80:0:0:1:0:0:1:0:0 | v a lib={LIB} | f b lib={LIB} | ',
            f'D ok=1 tg=32,8,1 edge=0,0,0 threads=0 os=24B119 | form=d opt=0 | k ok lib=data:{staged} | ',
            f'D ok=1 tg=32,8,1 edge=0,0,0 threads=0 os=24B119 | form=d opt=0 | k nope lib=data:{missing} | ',
            f'S ok=1 lib={LIB} name=f0 k=#0:53:01 | ',
        ]
        kept, other_builds, unstaged_data = plan.filter_corpus(
            lines, build='24B119', staged_data_shas={staged}
        )
        self.assertEqual(other_builds, 1)
        self.assertEqual(unstaged_data, 1)
        self.assertEqual(kept, [lines[1], lines[2], lines[4]])


if __name__ == '__main__':
    unittest.main()
