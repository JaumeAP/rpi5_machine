# SPDX-License-Identifier: GPL-2.0-or-later
"""scripts/qemu-tree, on a toy repository."""

import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))
SCRIPT = os.path.join(ROOT, 'scripts', 'qemu-tree')

ENV = dict(os.environ,
           GIT_AUTHOR_NAME='t', GIT_AUTHOR_EMAIL='t@localhost',
           GIT_COMMITTER_NAME='t', GIT_COMMITTER_EMAIL='t@localhost',
           GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_SYSTEM=os.devnull)


def lines(*changed):
    return ''.join(f'{word}\n' for word in changed or
                   ('one', 'two', 'three'))


class QemuTreeTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = tmp.name
        self.qemu = os.path.join(self.root, 'qemu')
        for sub in ('scripts', 'patches', 'overlay', 'qemu'):
            os.mkdir(os.path.join(self.root, sub))
        shutil.copy(SCRIPT, os.path.join(self.root, 'scripts'))
        self.git('init', '-q', cwd=self.root)
        self.git('commit', '-q', '--allow-empty', '-m', 'root',
                 cwd=self.root)
        self.git('init', '-q')
        self.write('qemu/f', lines())
        self.commit('base')

    def git(self, *args, cwd=None):
        return subprocess.run(['git', *args], cwd=cwd or self.qemu, env=ENV,
                              check=True, capture_output=True,
                              text=True).stdout

    def write(self, path, text):
        with open(os.path.join(self.root, path), 'w') as f:
            f.write(text)

    def read(self):
        with open(os.path.join(self.qemu, 'f')) as f:
            return f.read()

    def commit(self, message):
        self.git('add', '-A')
        self.git('commit', '-q', '-m', message)

    def patch(self, text):
        """Make patches/0001 turn the pristine f into text."""
        self.write('qemu/f', text)
        self.write('patches/0001-f.patch', self.git('diff', '--', 'f'))
        self.git('checkout', '--', 'f')

    def tree(self, command):
        return subprocess.run(
            [os.path.join(self.root, 'scripts', 'qemu-tree'), command],
            env=ENV, check=True, capture_output=True, text=True).stdout

    def move(self):
        """Move HEAD without touching f, as a pin bump elsewhere does."""
        self.write('qemu/other', 'new release\n')
        self.git('add', 'other')
        self.git('commit', '-q', '-m', 'release')

    def move_patched(self):
        """Move HEAD with the patched files carried over."""
        self.git('stash', '-q')
        self.move()
        self.git('stash', 'pop', '-q')

    def apply_old(self):
        self.patch(lines('one', 'old', 'three'))
        saved = os.path.join(self.root, 'patches', '0001-f.patch')
        with open(saved) as f:
            text = f.read()
        self.tree('apply')
        self.move_patched()
        return saved, text

    def test_changed_patch_replaces_the_old_one(self):
        saved, text = self.apply_old()
        with open(saved, 'w') as f:
            f.write(text.replace('+old', '+new'))
        self.tree('apply')
        self.assertEqual(self.read(), lines('one', 'new', 'three'))
        self.tree('unapply')
        self.assertEqual(self.read(), lines())

    def test_removed_patch_is_reverted(self):
        saved, _ = self.apply_old()
        os.remove(saved)
        self.tree('unapply')
        self.assertEqual(self.read(), lines())

    def test_unchanged_patch_stays_applied(self):
        self.apply_old()
        self.tree('apply')
        self.assertEqual(self.read(), lines('one', 'old', 'three'))
        self.tree('unapply')
        self.assertEqual(self.read(), lines())

    def test_restored_file_is_patched_again(self):
        self.patch(lines('one', 'old', 'three'))
        self.tree('apply')
        self.git('checkout', '--', 'f')
        self.tree('apply')
        self.assertEqual(self.read(), lines('one', 'old', 'three'))

    def test_change_absorbed_upstream_is_kept(self):
        self.patch(lines('one', 'old', 'three'))
        self.tree('apply')
        self.commit('upstream takes the change')
        os.remove(os.path.join(self.root, 'patches', '0001-f.patch'))
        self.tree('unapply')
        self.assertEqual(self.read(), lines('one', 'old', 'three'))

    def test_status_leaves_a_moved_tree_alone(self):
        saved, _ = self.apply_old()
        os.remove(saved)
        self.assertIn('0001-f.patch (still applied)', self.tree('status'))
        self.assertEqual(self.read(), lines('one', 'old', 'three'))
        self.assertIn('qemu/ moved', self.tree('status'))
        self.tree('unapply')
        self.assertEqual(self.read(), lines())

    def test_status_after_a_move_looks_at_the_files(self):
        """Of two patches to neighbouring lines, which git cannot revert
        one by one, and of one changed or removed since"""
        self.patch(lines('one', 'old', 'three'))
        self.write('qemu/f', lines('one', 'old', 'three'))
        self.git('add', 'f')
        self.write('qemu/f', lines('one', 'old', 'last'))
        self.write('patches/0002-f.patch', self.git('diff', '--', 'f'))
        self.git('reset', '-q', '--hard')
        self.tree('apply')
        self.assertEqual(self.read(), lines('one', 'old', 'last'))
        self.move_patched()
        status = self.tree('status')
        self.assertRegex(status, r'applied +0001-f\.patch\n')
        self.assertRegex(status, r'applied +0002-f\.patch\n')
        first = os.path.join(self.root, 'patches', '0001-f.patch')
        with open(first) as f:
            text = f.read()
        self.write('patches/0001-f.patch', text.replace('+old', '+new'))
        self.assertRegex(self.tree('status'), r'outdated +0001-f\.patch')
        self.git('checkout', '--', 'f')
        self.assertRegex(self.tree('status'), r'pending +0001-f\.patch\n')
        os.remove(first)
        self.assertNotIn('0001-f.patch', self.tree('status'))

    def test_overlay_is_linked(self):
        os.makedirs(os.path.join(self.root, 'overlay', 'hw', 'arm'))
        names = ('top.c', 'hw/arm/nested.c')
        for name in names:
            self.write(f'overlay/{name}', name)
        self.tree('apply')
        for name in names:
            link = os.path.join(self.qemu, name)
            self.assertTrue(os.path.islink(link))
            with open(link) as f:
                self.assertEqual(f.read(), name)
        self.tree('unapply')
        for name in names:
            self.assertFalse(os.path.lexists(os.path.join(self.qemu, name)))

    def test_status_leaves_qemu_alone_after_a_move(self):
        saved, text = self.apply_old()
        with open(saved, 'w') as f:
            f.write(text.replace('+old', '+new'))
        self.tree('status')
        self.assertEqual(self.read(), lines('one', 'old', 'three'))
        self.tree('apply')
        self.assertEqual(self.read(), lines('one', 'new', 'three'))

    def test_absorbed_patch_is_kept_when_still_listed(self):
        self.patch(lines('one', 'old', 'three'))
        self.tree('apply')
        self.commit('upstream takes the change')
        self.tree('unapply')
        self.assertEqual(self.read(), lines('one', 'old', 'three'))

    def run_tree(self, *args):
        return subprocess.run(
            [os.path.join(self.root, 'scripts', 'qemu-tree'), *args],
            env=dict(ENV, GIT_EDITOR='true'), capture_output=True, text=True)

    def test_new_and_refresh_refuse_a_moved_tree(self):
        saved, text = self.apply_old()
        with open(saved, 'w') as f:
            f.write(text.replace('+old', '+new'))
        for args in (('new', 'more', 'f'), ('refresh', '0001-f.patch')):
            done = self.run_tree(*args)
            self.assertNotEqual(done.returncode, 0, args)
            self.assertIn("run 'make apply' first", done.stderr)
            # Not reverted to the pristine file, as following the move would
            self.assertEqual(self.read(), lines('one', 'old', 'three'))
        self.assertEqual(os.listdir(os.path.join(self.root, 'patches')),
                         ['0001-f.patch'])

    def test_refresh_and_new_work_on_an_unmoved_tree(self):
        self.tree('apply')
        self.write('qemu/f', lines('one', 'new', 'three'))
        made = self.run_tree('new', 'f', 'f')
        self.assertEqual(made.returncode, 0, made.stderr)
        self.write('qemu/f', lines('one', 'newer', 'three'))
        done = self.run_tree('refresh', '0001-f.patch')
        self.assertEqual(done.returncode, 0, done.stderr)
        with open(os.path.join(self.root, 'patches', '0001-f.patch')) as f:
            self.assertIn('+newer\n', f.read())

    def test_removed_new_file_patch_is_reverted(self):
        self.write('qemu/n', 'hello\n')
        self.git('add', '-N', 'n')
        self.write('patches/0001-n.patch', self.git('diff', '--', 'n'))
        self.git('reset', '-q', 'n')
        os.remove(os.path.join(self.qemu, 'n'))
        self.tree('apply')
        self.assertTrue(os.path.exists(os.path.join(self.qemu, 'n')))
        self.move()
        os.remove(os.path.join(self.root, 'patches', '0001-n.patch'))
        self.tree('unapply')
        self.assertFalse(os.path.exists(os.path.join(self.qemu, 'n')))


if __name__ == '__main__':
    unittest.main()
