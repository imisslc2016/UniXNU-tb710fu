import json
import unittest

from tb710fu_boot_layout import check


class BootLayoutTests(unittest.TestCase):
    legacy = '#define BLOCK_SIZE   SIZE_2MB\n'
    modern = '  # define BLOCK_SIZE SIZE_32MB // aligned to the 16K L2 block\n'

    @staticmethod
    def inputs(shift, enabled=None):
        flag = ' -DXNU_ARM64_16K_PAGES=1' if shift == 14 else ''
        if enabled is None:
            enabled = shift == 12
        cmd = json.dumps(dict(file='bsd/kern/ubc_subr.c', output='ubc_subr.o', arguments=[
            'clang', '-D', f'XNU_NATIVE_CS_HASH_CACHE={int(enabled)}', *flag.split()])) + ',\n'
        return (f'CONFIG_XNU_EXTRA_CFLAGS="-Wno-unused{flag} -DXNU_TB710FU_CDC=1"\n'
                'CONFIG_XNU_NATIVE_CS_HASH_CACHE=y\n'
                f'CONFIG_XNU_NATIVE_CS_HASH_CACHE={"y" if enabled else "n"}\n',
                f'#define PGSHIFT {shift}\n#define PGSHIFT_NUM {shift}\n', cmd)

    def test_4k_original_firmware(self):
        report = check(*self.inputs(12), self.legacy)
        self.assertEqual((report['kernel_page_bytes'], report['darwinboot_block_bytes']),
                         (4096, 2 << 20))

    def test_16k_needs_new_loader(self):
        with self.assertRaisesRegex(ValueError, 'need 32 MiB'):
            check(*self.inputs(14), self.legacy)
        self.assertEqual(check(*self.inputs(14), self.modern)['kernel_page_bytes'], 16384)

    def test_reused_objects_and_inconsistent_defines(self):
        config, asm, cmd = self.inputs(12)
        for other in [self.inputs(14)[1], asm.replace('NUM 12', 'NUM 14'), asm + asm, '']:
            with self.subTest(assym=other), self.assertRaises(ValueError):
                check(config, other, cmd, self.modern)
        with self.assertRaises(ValueError):
            check(config + self.inputs(14)[0], asm, cmd, self.modern)

    def test_4k_cannot_drop_the_16k_signature_path(self):
        with self.assertRaisesRegex(ValueError, '16 KiB CodeDirectory'):
            check(*self.inputs(12, False), self.legacy)
        config, asm, cmd = self.inputs(12)
        report = check(config, asm, cmd, self.legacy)
        self.assertTrue(report['native_cs_hash_cache'])
        with self.assertRaisesRegex(ValueError, 'missing or invalid'):
            check(config.split('CONFIG_XNU_NATIVE')[0], asm, cmd, self.legacy)

    def test_stale_or_incomplete_object_command(self):
        config, asm, cmd = self.inputs(12)
        for other in [self.inputs(12, False)[2], self.inputs(14, True)[2],
                      cmd.replace('ubc_subr.c', 'kern_exec.c'), '{}',
                      cmd.replace('XNU_NATIVE_CS_HASH_CACHE', 'OTHER'),
                      cmd.replace('"clang"', '"clang", "-UXNU_NATIVE_CS_HASH_CACHE"')]:
            with self.subTest(command=other), self.assertRaises(ValueError):
                check(config, asm, other, self.legacy)

    def test_unknown_alignment_is_not_evidence(self):
        for source in ['/* ' + self.modern + ' */', self.legacy + self.modern,
                       '#define BLOCK_SIZE OTHER', '#define BLOCK_SIZE SIZE_32MB * 0']:
            with self.subTest(source=source), self.assertRaises(ValueError):
                check(*self.inputs(14), source)


if __name__ == '__main__':
    unittest.main()
