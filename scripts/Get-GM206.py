#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Download the GTX 960 firmware for personal use from linux-firmware.
Only the downloader is MPL-2.0. NVIDIA's license governs the firmware.
"""
import hashlib
from pathlib import Path
import sys
import urllib.request
from zipfile import ZipFile, ZIP_DEFLATED

BASE = 'https://gitlab.com/kernel-firmware/linux-firmware/-/raw/main/'
FILES = {
    'acr/bl.bin': ('gm200/acr/bl.bin', '5b6abc625aefb3cd2a8617d87f1a8308e98fcfc1dfffe0857d77a5185dd45965'),
    'acr/ucode_load.bin': ('gm206/acr/ucode_load.bin', '2621ad9ea92995814e0327365b3ffeb367433da4c9b1fc0c4c14f93e58915792'),
    'acr/ucode_unload.bin': ('gm206/acr/ucode_unload.bin', 'e716e6479860a94e746420b26c26eb7486c87898d36a1c882211191e116315a7'),
    'gr/fecs_bl.bin': ('gm200/gr/fecs_bl.bin', '58a14906a9ad69a141ea417481a9464928aa0e56cff98a35753d712a91029ac7'),
    'gr/fecs_data.bin': ('gm206/gr/fecs_data.bin', '47d32161bd243261be59a7ebbe184681f6d0f7d43b62fba60559d90dc83c4061'),
    'gr/fecs_inst.bin': ('gm200/gr/fecs_inst.bin', '674bdbcf56f011820838ff334688fb8a027aef6ca18371ac382d205491954ef8'),
    'gr/fecs_sig.bin': ('gm206/gr/fecs_sig.bin', '2845a954e261632b1b1593263e7ce44ed3bd3404dbe12a6043dec8930135c28f'),
    'gr/gpccs_bl.bin': ('gm200/gr/gpccs_bl.bin', 'af1d42219e8184c10ab89fcd93607b36b2240c9c56e239ec797946890c8064c2'),
    'gr/gpccs_data.bin': ('gm206/gr/gpccs_data.bin', 'e665c3469164e179ea791bfb5e25261830054ccd12616481b627e731045088ca'),
    'gr/gpccs_inst.bin': ('gm200/gr/gpccs_inst.bin', '2dc59a73d9e5551c69b9c1e6e305de3e6fc701f2d9b92a710be416a54da591b7'),
    'gr/gpccs_sig.bin': ('gm206/gr/gpccs_sig.bin', '07f6fe18cf0313ec6064e3f1712fc180a208c5f1712fc754c9b5635340aee9f2'),
    'gr/sw_bundle_init.bin': ('gm200/gr/sw_bundle_init.bin', 'b5732f4e412384f411d3d7e5ec1fcbcc95b93b68957cecf6e351bb6a62675df0'),
    'gr/sw_ctx.bin': ('gm200/gr/sw_ctx.bin', 'bf11e39dfc6b516319bf8834ae74619b89f86993b629b32e372f2d37101fa3a1'),
    'gr/sw_method_init.bin': ('gm200/gr/sw_method_init.bin', '6372e2f6f547d7bd086beb066ce46ac379795f95c38eeeedd9e13c7b32515b24'),
    'gr/sw_nonctx.bin': ('gm200/gr/sw_nonctx.bin', 'bd9bd74512a6e4e6c255575c059b85e09635f6a4e9033458d5515899fb63b277'),
}


def get(path):
    with urllib.request.urlopen(BASE + path, timeout=30) as response:
        return response.read(2 * 1024 * 1024)


def main():
    dest = Path('gm206.zip')
    if dest.exists():
        sys.exit('gm206.zip already exists. Move it before running again.')

    print('NVIDIA firmware license:', BASE + 'LICENSES/LICENCE.nvidia')
    terms = get('LICENSES/LICENCE.nvidia')
    if b'NVIDIA' not in terms or b'GRANT OF LICENSE' not in terms:
        sys.exit('Could not verify the license file.')
    print(terms.decode('utf-8', errors='replace').encode('ascii', errors='replace').decode('ascii'))
    if input('Have you read and accepted the NVIDIA license for your own use? [y/N] ').strip().lower() not in ('y', 'yes'):
        print('Cancelled. No firmware downloaded.')
        return

    blobs = {}
    for name, (source, digest) in FILES.items():
        print('Checking', name, flush=True)
        data = get('nvidia/' + source)
        if hashlib.sha256(data).hexdigest() != digest:
            sys.exit('Unexpected file contents for ' + name + '. No archive created.')
        blobs[name] = data

    with ZipFile(dest, 'x', ZIP_DEFLATED) as archive:
        archive.writestr('gm206/LICENCE.nvidia', terms)
        for name, data in blobs.items():
            archive.writestr('gm206/' + name, data)
    print('Verified 15 files. Extract gm206.zip to RAM: on the Amiga.')


if __name__ == '__main__':
    try:
        main()
    except OSError as exc:
        sys.exit('Could not complete the download. ' + str(exc))
