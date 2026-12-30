# SPDX-License-Identifier: GPL-2.0-or-later
"""scripts/qemu-tree across a move of qemu/, on a toy repository."""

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


class HeadMoveTest(unittest.TestCase):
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
        subprocess.run([os.path.join(self.root, 'scripts', 'qemu-tree'),
                        command], env=ENV, check=True, capture_output=True)

    def move(self):
        """Move HEAD without touching f, as a pin bump elsewhere does."""
        self.write('qemu/other', 'new release\n')
        self.git('add', 'other')
        self.git('commit', '-q', '-m', 'release')

    def apply_old(self):
        self.patch(lines('one', 'old', 'three'))
        saved = os.path.join(self.root, 'patches', '0001-f.patch')
        with open(saved) as f:
            text = f.read()
        self.tree('apply')
        self.git('stash', '-q')
        self.move()
        self.git('stash', 'pop', '-q')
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

    def test_change_absorbed_upstream_is_kept(self):
        self.patch(lines('one', 'old', 'three'))
        self.tree('apply')
        self.commit('upstream takes the change')
        os.remove(os.path.join(self.root, 'patches', '0001-f.patch'))
        self.tree('unapply')
        self.assertEqual(self.read(), lines('one', 'old', 'three'))


if __name__ == '__main__':
    unittest.main()
