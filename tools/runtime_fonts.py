# Copyright 2026 The Krypton Authors
# Use of this source code is governed by the GPL-3.0 license in LICENSE.
"""Pinned interface fonts and accompanying notices for Windows releases."""
import hashlib

FONT_FILES = {
    'fonts/atkinson-hyperlegible-next/OFL.txt': (
        4431, 'aca6a428580965d2297d1b718042dd427c2a9443ece3b0d02d758e161e0c4030'),
    'fonts/atkinson-hyperlegible-next/atkinson-hyperlegible-next-variable.ttf': (
        114552, '5a455d1cfa099b601ab70751bb9673e8fe1854dc4500c80e1a220d0d75e31745'),
    'fonts/dm-sans/OFL.txt': (
        4482, '9af36190332437f5ecd09974de43c1f7c77a310a996cdd8ceb25628b458840e1'),
    'fonts/dm-sans/dm-sans-variable.ttf': (
        252888, 'a023f465d2f26d8f56c6e3cac6aece08b7a66eb75b4d75eeef9df838c53c81f6'),
    'fonts/geist/OFL.txt': (
        4384, '021caa749f89fecd7c2e40a50499de29e84d2bc19251659b47d499c2fbfffc17'),
    'fonts/geist/geist-variable.ttf': (
        169056, 'b34955a09f71d9ac4b67e54cedb1825d3d5264c7992dbbafa0802080d617e241'),
    'fonts/ibm-plex-sans/OFL.txt': (
        4360, '91c25c350d3cac39da2736d74f7ba37ef648f5237a4e330a240615bc8d8c4360'),
    'fonts/ibm-plex-sans/ibm-plex-sans-variable.ttf': (
        537852, '3ed3ea3b1b3854afdf3306e9ab60773ec03cd7466bf0017131c166d943408713'),
    'fonts/inter/OFL.txt': (
        4380, '262481e844521b326f5ecd053e59b98c8b2da78c8ee1bdbb6e8174305e54935a'),
    'fonts/inter/inter-variable.ttf': (
        879708, '4989b125924991b90d05b2d16e0e388c48f7d5bb8b30539bbf9c755278d0ccaf'),
    'fonts/manrope/OFL.txt': (
        4387, '58172e0c0fac2cda8a37b348164bb55e44b0e69051e557e92b1d3f6910141f7b'),
    'fonts/manrope/manrope-variable.ttf': (
        164700, '3ae11c49db0455a3cc33e37d380f20fdb8c7f8b41dc07625c177e3d87a9d6ae6'),
    'fonts/plus-jakarta-sans/OFL.txt': (
        4402, '995c7199cab65954f545996326755daee7b63cc6b42b06c13da1f9502ab08a99'),
    'fonts/plus-jakarta-sans/plus-jakarta-sans-variable.ttf': (
        182180, '3c9102733d96af218ea12aab89fd2c04a6d3c2bee9acf37057fc9b29139b451b'),
}


def verify_fonts(directory):
    root = directory.resolve()
    for name, (size, expected) in FONT_FILES.items():
        path = directory / name
        if (path.is_symlink() or not path.is_file()
                or not path.resolve().is_relative_to(root)
                or path.stat().st_size != size
                or hashlib.sha256(path.read_bytes()).hexdigest() != expected):
            raise ValueError(f'Missing or altered bundled interface font file: {name}')
