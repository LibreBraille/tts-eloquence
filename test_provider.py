"""Provider tests. Run after build.sh. Environment:

  PROVIDER_DIR        where build.sh wrote provider and provider-host (default: ./dist)
  QEMU_ARM            a command that runs ARM Linux programs, such as
                      "qemu-arm -cpu cortex-a8 -r 5.10.0". The cortex-a8 model
                      checks the ARMv7/Thumb-2/VFPv3 baseline; it does not stand in
                      for a reader. When it is unset the ARM tests are skipped.
  PACKAGE_DIR, RECIPE a staged package tree (the recipe's $pkgdir) and the recipe's
                      package.yaml, for the package content test. Skipped when unset.
  BROKER_TEST_BINARY  optional speech broker executable, for the broker test.
"""
from pathlib import Path
import hashlib
import os
import re
import shlex
import shutil
import struct
import subprocess
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor

ROOT = Path(__file__).resolve().parent
PROVIDERS = Path(os.environ.get('PROVIDER_DIR', ROOT / 'dist')).resolve()
QEMU = shlex.split(os.environ.get('QEMU_ARM', ''))
PACKAGE_DIR = Path(os.environ['PACKAGE_DIR']).resolve() if os.environ.get('PACKAGE_DIR') else None
RECIPE = Path(os.environ['RECIPE']).resolve() if os.environ.get('RECIPE') else None


class Cases:
    """Every provider check. The classes at the end run them on the host and on ARM."""
    binary = None

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.env = dict(os.environ, NLS_AUDIO_ROOT=self.tmp.name)

    def run_provider(self, *args, text=b'Hello, this is a speech test.'):
        return subprocess.run([*self.binary, *args], input=text, capture_output=True,
                              env=self.env, timeout=90)

    def option(self, key, value):
        result = self.run_provider('option-set', key, value)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, b'')

    def audio(self, voice='v1', rate='190', text=b'Hello, this is a speech test.'):
        result = self.run_provider('synthesize', voice, rate, text=text)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout[:4], b'RIFF')
        self.assertGreater(len(result.stdout), 200)
        self.assertTrue(any(result.stdout[44:]))
        return result.stdout

    def test_catalog_preserves_aliases_and_covers_all_languages(self):
        result = self.run_provider('voices')
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = [row.split('\t') for row in result.stdout.decode().splitlines()]
        self.assertEqual(len(rows), 120)
        self.assertTrue(all(len(row) == 3 for row in rows))
        self.assertEqual([row[0] for row in rows[:8]], ['v%d' % n for n in range(1, 9)])
        self.assertEqual(len({row[2] for row in rows}), 15)

    def test_schema_is_bounded_and_complete(self):
        result = self.run_provider('schema')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertLess(len(result.stdout), 65536)
        rows = result.stdout.decode().splitlines()
        self.assertEqual(rows[0], 'settings\t1')
        settings = [row.split('\t') for row in rows[1:] if row.startswith('setting\t')]
        self.assertTrue(all(len(row) == 9 for row in settings))
        keys = {row[1] for row in settings}
        self.assertEqual(len(keys), len(settings))
        self.assertLessEqual(len(settings), 64)
        self.assertTrue({'pitch_hz', 'rate_mode', 'native_speed', 'exact_wpm', 'dictionary_main',
                         'dictionary_root', 'dictionary_abbreviations', 'community_dictionaries',
                         'eq_filter5_width', 'german_glide_softness', 'camel_case'} <= keys)
        self.assertNotIn('language', keys)
        bulk = self.run_provider('option-values')
        self.assertEqual(bulk.returncode, 0, bulk.stderr)
        lines = [row.split('\t') for row in bulk.stdout.decode().splitlines()]
        self.assertEqual(lines[0], ['values', '1'])
        self.assertTrue(all(len(row) == 3 and row[0] == 'value' for row in lines[1:]))
        self.assertEqual({row[1] for row in lines[1:]}, keys)

    def test_nullable_anatomy_and_atomic_persistence(self):
        self.assertEqual(self.run_provider('option-get', 'pitch').stdout, b'\n')
        self.option('pitch', '80')
        self.assertEqual(self.run_provider('option-get', 'pitch').stdout, b'80\n')
        config = Path(self.tmp.name) / 'opt/etc/bread-speech/engines/openevv.conf'
        before = config.read_bytes()
        for key, value in [('pitch', '101'), ('pitch', '1x'), ('pitch', '+2'),
                           ('pitch', '1\nfoo'), ('unknown', '1'), ('mellow', 'true'),
                           ('sample_rate', '12345'), ('dictionary_main', 'relative.dic')]:
            result = self.run_provider('option-set', key, value)
            self.assertNotEqual(result.returncode, 0, (key, value))
            self.assertEqual(config.read_bytes(), before)
        self.option('pitch', '')
        self.assertEqual(self.run_provider('option-get', 'pitch').stdout, b'\n')
        self.assertFalse(list(config.parent.glob('*.tmp*')))

    def test_rate_pitch_and_filter_options_change_real_pcm(self):
        normal = self.audio()
        self.option('pitch', '90')
        pitched = self.audio()
        self.assertNotEqual(hashlib.sha256(normal).digest(), hashlib.sha256(pitched).digest())
        self.option('pitch', '')
        self.option('eq_enabled', '1')
        self.option('eq_filter1_enabled', '1')
        self.option('eq_filter1_frequency', '1000')
        self.option('eq_filter1_gain', '10')
        filtered = self.audio()
        self.assertNotEqual(normal, filtered)
        self.option('eq_filter1_enabled', '0')
        self.option('rate_mode', 'wpm')
        self.option('exact_wpm', '400')
        self.assertLess(len(self.audio()), len(normal))

    def test_equalizer_presets_and_custom_retention(self):
        normal = self.audio()
        self.option('eq_preset', 'warm')
        self.assertEqual(self.run_provider('option-get', 'eq_enabled').stdout, b'0\n')
        self.assertEqual(normal, self.audio())
        self.option('eq_enabled', '1')
        self.assertNotEqual(normal, self.audio())
        def bulk():
            lines = self.run_provider('option-values').stdout.decode().splitlines()[1:]
            return {key: value for _, key, value in (line.split('\t') for line in lines)}
        presets = {'balanced': (0, 0, 0), 'warm': (4, 0, -1),
                   'bright': (-1, 0, 4), 'smooth': (0, -1, -4)}
        for name, expected in presets.items():
            self.option('eq_preset', name)
            state = bulk()
            self.assertEqual(state['eq_preset'], name)
            self.assertEqual(tuple(int(state[key]) for key in ('eq_low', 'eq_mid', 'eq_high')), expected)
        self.option('eq_low', '3')
        state = bulk()
        self.assertEqual(state['eq_preset'], 'custom')
        self.assertEqual(tuple(int(state[key]) for key in ('eq_low', 'eq_mid', 'eq_high')), (3, -1, -4))
        custom = self.audio()
        self.option('eq_preset', 'warm')
        self.option('eq_preset', 'custom')
        self.assertEqual(custom, self.audio())
        self.assertEqual(bulk()['eq_low'], '3')

    def test_sample_rate_exact_hz_and_invalid_text(self):
        self.option('sample_rate', '16000')
        self.assertEqual(struct.unpack_from('<I', self.audio(), 24)[0], 16000)
        self.option('pitch_hz', '7000')
        before = self.run_provider('option-get', 'sample_rate').stdout
        self.assertNotEqual(self.run_provider('option-set', 'sample_rate', '11025').returncode, 0)
        self.assertEqual(self.run_provider('option-get', 'sample_rate').stdout, before)
        for text in (b'bad\0text', b'\xc0\xaf', b'\xed\xa0\x80', b'a' * 16385):
            result = self.run_provider('synthesize', 'v1', '190', text=text)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(result.stdout, b'')

    def test_utf8_languages_and_native_dictionary(self):
        self.audio('de-DE-v1', text='Guten Tag, schöne Welt.'.encode())
        self.audio('el-GR-v1', text='Καλημέρα.'.encode())
        before = self.audio(text=b'Foobarquux.')
        dictionary = Path(self.tmp.name) / 'personal.dic'
        dictionary.write_bytes(b'Foobarquux\thello\n')
        self.option('dictionary_main', '/personal.dic')
        after = self.audio(text=b'Foobarquux.')
        self.assertNotEqual(before, after)

    def test_boolean_values_are_canonical_and_symlinks_are_rejected(self):
        self.assertNotEqual(self.run_provider('option-set', 'mellow', '01').returncode, 0)
        target = Path(self.tmp.name) / 'outside'
        target.write_text('keep')
        directory = Path(self.tmp.name) / 'opt/etc/bread-speech/engines'
        directory.mkdir(parents=True, exist_ok=True)
        (directory / 'openevv.conf').symlink_to(target)
        self.assertNotEqual(self.run_provider('option-set', 'pitch', '50').returncode, 0)
        self.assertEqual(target.read_text(), 'keep')

    def test_symlinked_install_prefix_persists_settings_and_synthesizes(self):
        for absolute in (False, True):
            with self.subTest(absolute=absolute):
                root = Path(self.tmp.name) / str(absolute)
                target = root / 'mnt/user/privatedata/entware'
                target.mkdir(parents=True)
                (root / 'opt').symlink_to(target if absolute else 'mnt/user/privatedata/entware')
                self.env['NLS_AUDIO_ROOT'] = str(root)
                initial = self.run_provider('option-get', 'pitch')
                self.assertEqual(initial.returncode, 0, initial.stderr)
                self.assertEqual(initial.stdout, b'\n')
                normal = self.audio()
                self.option('pitch', '82')
                saved = self.run_provider('option-get', 'pitch')
                self.assertEqual(saved.returncode, 0, saved.stderr)
                self.assertEqual(saved.stdout, b'82\n')
                bulk = self.run_provider('option-values')
                self.assertEqual(bulk.returncode, 0, bulk.stderr)
                self.assertIn(b'value\tpitch\t82\n', bulk.stdout)
                self.assertIn(b'pitch=82\n', (target / 'etc/bread-speech/engines/openevv.conf').read_bytes())
                self.assertNotEqual(normal, self.audio())

    def test_managed_config_directories_reject_symlinks_under_install_prefix(self):
        for component in ('etc', 'etc/bread-speech', 'etc/bread-speech/engines'):
            with self.subTest(component=component):
                root = Path(self.tmp.name) / component.replace('/', '-')
                target = root / 'entware'
                target.mkdir(parents=True)
                (root / 'opt').symlink_to('entware')
                outside = root / 'outside'
                outside.mkdir()
                link = target / component
                link.parent.mkdir(parents=True, exist_ok=True)
                link.symlink_to(outside)
                self.env['NLS_AUDIO_ROOT'] = str(root)
                for args in (('option-get', 'pitch'), ('option-set', 'pitch', '82'),
                             ('option-values',), ('synthesize', 'v1', '190')):
                    result = self.run_provider(*args)
                    self.assertNotEqual(result.returncode, 0, args)
                    self.assertEqual(result.stdout, b'')
                self.assertEqual(list(outside.iterdir()), [])

    def test_lock_and_config_symlinks_are_rejected_under_install_prefix(self):
        for name in ('openevv.lock', 'openevv.conf'):
            with self.subTest(name=name):
                root = Path(self.tmp.name) / name
                directory = root / 'entware/etc/bread-speech/engines'
                directory.mkdir(parents=True)
                (root / 'opt').symlink_to('entware')
                outside = root / 'outside'
                outside.write_bytes(b'pitch=50\n')
                (directory / name).symlink_to(outside)
                self.env['NLS_AUDIO_ROOT'] = str(root)
                for args in (('option-get', 'pitch'), ('option-set', 'pitch', '82'),
                             ('option-values',), ('synthesize', 'v1', '190')):
                    result = self.run_provider(*args)
                    self.assertNotEqual(result.returncode, 0, args)
                    self.assertEqual(result.stdout, b'')
                self.assertEqual(outside.read_bytes(), b'pitch=50\n')

    def test_parallel_updates_do_not_lose_other_keys(self):
        changes = [('pitch', '82'), ('head_size', '60'), ('roughness', '8'), ('inflection', '40')]
        with ThreadPoolExecutor(max_workers=4) as pool:
            results = list(pool.map(lambda change: self.run_provider('option-set', *change), changes))
        self.assertTrue(all(result.returncode == 0 for result in results))
        for key, expected in changes:
            self.assertEqual(self.run_provider('option-get', key).stdout, (expected + '\n').encode())

    def test_each_profile_and_language_produces_audio(self):
        hashes = {hashlib.sha256(self.audio('v%d' % n)).digest() for n in range(1, 9)}
        self.assertEqual(len(hashes), 8)
        samples = {'en-GB': 'Good morning.', 'es-ES': 'Buenos días.', 'es-MX': 'Buenos días.',
                   'fr-FR': 'Bonjour.', 'fr-CA': 'Bonjour.', 'de-DE': 'Guten Tag.',
                   'it-IT': 'Buongiorno.', 'zh-CN': '你好。', 'zh-TW': '你好。',
                   'pt-BR': 'Bom dia.', 'ja-JP': 'こんにちは。', 'fi-FI': 'Hyvää päivää.',
                   'ko-KR': '안녕하세요.', 'el-GR': 'Καλημέρα.'}
        for locale, text in samples.items():
            with self.subTest(locale=locale):
                self.audio(locale + '-v1', text=text.encode())

    def test_cancelled_stream_exits_promptly(self):
        process = subprocess.Popen([*self.binary, 'synthesize', 'v1', '80'],
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, env=self.env)
        try:
            process.stdin.write(b'A long sentence about the world. ' * 300)
            process.stdin.close()
            self.assertEqual(process.stdout.read(44)[:4], b'RIFF')
            process.terminate()
            self.assertNotEqual(process.wait(timeout=5), 0)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            process.stdout.close()
            process.stderr.close()

    @unittest.skipUnless(PACKAGE_DIR and RECIPE, 'PACKAGE_DIR and RECIPE were not supplied')
    def test_package_contains_runtime_dictionaries_and_separate_source_notice(self):
        recipe = RECIPE.read_text()
        self.assertRegex(recipe, r'(?m)^  name: tts-eloquence$')
        self.assertRegex(recipe, r'id: openevv')
        self.assertNotRegex(recipe, r'(?m)^  (provides|replaces|conflicts):',
                            'Retired packages must not remain package aliases')
        # The source is tagged with its own version only, as vX.Y.Z. The recipe's package
        # version adds a revision after a dash and is not part of the source.
        source = re.search(r'(?m)^  source: (\S+)$', recipe).group(1)
        tag = re.fullmatch(r'https://github\.com/librebraille/tts-eloquence/archive/refs/tags/v(\d+\.\d+\.\d+)\.tar\.gz',
                           source)
        self.assertTrue(tag, 'source must be a tts-eloquence tag archive named vX.Y.Z: ' + source)
        self.assertIn('ELOQ_SOURCE_VERSION "' + tag.group(1) + '"', (ROOT / 'session.h').read_text())
        notice = (PACKAGE_DIR / 'opt/share/licenses/tts-eloquence/Corresponding-Source').read_text()
        self.assertIn(source, notice, 'the notice must point at the archive the package was built from')
        files = {path.relative_to(PACKAGE_DIR).as_posix() for path in PACKAGE_DIR.rglob('*') if path.is_file()}
        self.assertIn('opt/share/tts-eloquence/dictionaries/ENUmain.dic', files)
        self.assertIn('opt/share/licenses/tts-eloquence/Corresponding-Source', files)
        self.assertIn('opt/share/bread-speech/synthesizers/openevv.conf', files)
        self.assertIn('opt/lib/tts-eloquence/provider', files)
        self.assertNotIn('opt/lib/tts-OpenEVV/provider', files)
        self.assertTrue(all('/source/' not in name and not name.endswith('.tar.gz') for name in files))

    @unittest.skipUnless(os.environ.get('BROKER_TEST_BINARY'), 'optional broker executable was not supplied')
    def test_actual_broker_accepts_schema_bulk_and_locale_catalog(self):
        broker = os.environ['BROKER_TEST_BINARY']
        target = Path(self.tmp.name) / 'opt/lib/tts-eloquence/provider'
        target.parent.mkdir(parents=True)
        shutil.copyfile(PROVIDERS / 'provider-host', target)
        target.chmod(0o755)
        manifest = Path(self.tmp.name) / 'opt/share/bread-speech/synthesizers/openevv.conf'
        manifest.parent.mkdir(parents=True)
        shutil.copyfile(ROOT / 'synthesizer.conf', manifest)
        def call(*args):
            return subprocess.run([broker, *args], env=self.env, capture_output=True, timeout=5)
        for command in ('schema', 'option-values'):
            result = call(command, 'openevv')
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, self.run_provider(command).stdout)
        result = call('catalog')
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = [line.split('\t') for line in result.stdout.decode().splitlines()]
        self.assertEqual(len(rows), 120)
        self.assertTrue(all(len(row) == 6 for row in rows))
        self.assertEqual(len({row[4] for row in rows}), 15)
        self.assertEqual(call('option-set', 'openevv', 'pitch', '82').returncode, 0)
        self.assertEqual(call('option-get', 'openevv', 'pitch').stdout, b'82\n')


class HostProvider(Cases, unittest.TestCase):
    binary = [str(PROVIDERS / 'provider-host')]

    @classmethod
    def setUpClass(cls):
        assert (PROVIDERS / 'provider-host').is_file(), 'provider-host is missing; run build.sh first'


@unittest.skipUnless(QEMU, 'QEMU_ARM was not supplied')
class ArmProvider(Cases, unittest.TestCase):
    binary = QEMU + [str(PROVIDERS / 'provider')]


if __name__ == '__main__':
    unittest.main()
