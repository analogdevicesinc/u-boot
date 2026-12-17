#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Copyright 2026 Analog Devices Inc.
#
"""Build and inspect ADI ADSP OTP buffers for U-Boot's "fuse writebuff".

The buffer format and the rules U-Boot applies are described in
doc/board/adi/adsp-otp.rst. This tool writes buffers from a JSON
description that names the OTP fields; U-Boot checks every buffer against
the part's current OTP content before programming anything, so build with
--dry-run first and run it on the target to see what would be done.

Commands:
    build SPEC.json -o BUF.bin [--dry-run] [--library-dir DIR | --library FILE]
                                             write a buffer
    show FILE                                decode and check a buffer or an
                                             OTP library
    fields                                   list the OTP fields

Example SPEC.json for an ADSP-SC58x:

    {
      "soc": "sc58x",
      "flags": ["lock", "fsn-copy"],
      "fields": {
        "public_key0": { "file": "pubkey.bin" },
        "pvt_128key0": { "file": "enckey.bin" },
        "secure_emu_key": [ 0, 17, 34, 51, 68, 85, 102, 119,
                            136, 153, 170, 187, 204, 221, 238, 255 ],
        "gp1": { "offset": 14, "data": [ "0xbe", "0xef" ] },
        "boot_info": { "bcfg": { "pubkey1Inv": 1 } },
        "bootModeDisable": [ "uart" ],
        "antiroll_nv_cntr": 1
      }
    }

Data is always an array of bytes, in OTP address order: the first byte
goes to the lowest address. Each byte is an integer (0-255) or a "0x.."
string. Data must start at, and be a whole number of, the SoC's write
units (2 bytes on every SoC so far: they program 16-bit half-words).
"fields --soc SOC" lists the fields, sub-fields, boot modes and flags of a
SoC: sc58x, sc594 (ADSP-SC591/SC592/SC594), sc598 (ADSP-SC595/SC596/SC598)
or sc84x.

Field values:
  - an array of bytes: written from the start of the field (may be
    shorter than the field);
  - {"offset": N, "data": [bytes]}: bytes at byte offset N within the
    field;
  - {"file": "path"} (optionally with "offset"): the bytes of a binary
    file, in file order. The path is relative to SPEC.json. Key fields take
    the files adi_signtool uses, as they are, and check them:
      public_key0/1: the public key from "adi_signtool getkey -type BLKey"
        (56 bytes) or "-type BLKeyC" (C header), ECDSA-224; it must be a
        point on the secp224r1 curve. The ADSP-SC59x and the ADSP-SC84x
        also take ECDSA-256 keys (64 bytes, secp256r1);
      pvt_128key0-3: an AES-128 key file as given to adi_signtool's
        -enckey (BLx) or -wrapkey (BLw), 16 bytes.
    Their bytes go into the OTP unchanged: the boot ROM of the ADSP-SC58x
    reads both keys in the order adi_signtool writes them, which is assumed
    for the other families;
  - secure_emu_key: also {"userkey": [USERKEY0, USERKEY1, USERKEY2,
    USERKEY3]}, the four 32-bit values a debugger presents to unlock the
    part (OpenOCD: "set USERKEY0_Proc0 0x..."). The boot ROM of the
    ADSP-SC58x loads OTP word n into TAPC_SDBGKEYn, so USERKEYn goes to
    0x1c8 + 4n, little-endian; the same is assumed for the other families.
    The ADSP-SC59x and the ADSP-SC84x have two keys, secure_emu_key0 and
    secure_emu_key1, each with four values on the ADSP-SC59x and eight
    values (USERKEY0-7) on the ADSP-SC84x;
  - boot_info: also an object of named sub-fields in groups ("cgu", "bcmd",
    "bcfg", "val14" on the ADSP-SC58x; see "fields"), each an integer; the
    tool packs them into the field's bytes and unnamed sub-fields stay
    unrequested;
  - bootModeDisable: an integer, or an array of boot mode names;
  - emu_key_disable (ADSP-SC59x, ADSP-SC84x): also an object,
    {"emu_key0_disable": 1};
  - counters (antiroll_nv_cntr): the target count, an integer.
Zero bytes are never programmed, so fields can be left out or partly
filled. A top-level "raw" array of {"offset": N, "data": [bytes]} objects
writes bytes at absolute OTP offsets.

The ADSP-SC59x and the ADSP-SC84x are programmed through an OTP library,
which is a binary from Analog Devices that U-Boot executes. "build" adds the
library of the SoC to the buffer automatically; the description does not
mention it. The library is the file adsp-uboot-otp-lib-<family>.bin
(adsp-uboot-otp-lib-sc594.bin, adsp-uboot-otp-lib-sc598.bin or
adsp-uboot-otp-lib-sc84x.bin). "build" reads it from the directory given
with --library-dir or, without this option, in the ADSP_OTP_LIB_DIR
environment variable. Alternatively, --library names the library file
itself.

"build" and "show" print the version of the library, its build information
(the commit and the toolchain that it was built with) and its SHA-256.
"""

import argparse
import hashlib
import json
import struct
import sys
import zlib

MAGIC = 0x50544F41  # "AOTP"
VERSION = 1
HDR_FMT = "<IHHIIIIII"
HDR_SIZE = struct.calcsize(HDR_FMT)
ENTRY_FMT = "<HHII"
ENTRY_SIZE = struct.calcsize(ENTRY_FMT)
MAX_SIZE = 0x10000

ENTRY_DATA = 1
ENTRY_COUNTER = 2
ENTRY_LIBRARY = 3

# The OTP library of a SoC family (include/adsp_otp_lib.h): the format of its
# header
LIB_MAGIC = 0x424C4F41  # "AOLB"
LIB_ABI_MAJOR = 1
LIB_HDR_FMT = "<IHHIIIII"
LIB_HDR_SIZE = struct.calcsize(LIB_HDR_FMT)
LIB_ARCH_ARM = 1
LIB_ARCH_ARM64 = 2
LIB_ARCHS = {LIB_ARCH_ARM: "arm", LIB_ARCH_ARM64: "arm64"}
# The file name of the OTP library of a SoC family
LIB_FILE = "adsp-uboot-otp-lib-{}.bin"
# The environment variable that names the directory with the OTP libraries,
# unless --library-dir or --library is given
LIB_DIR_ENV = "ADSP_OTP_LIB_DIR"

CORE_FLAGS = {"lock": 1 << 0, "dry-run": 1 << 1}


class SocSC58x:
    """ADSP-SC58x OTP layout (drivers/misc/adsp-otp-sc58x.c)"""

    name = "sc58x"
    soc_id = 0x38354353  # "SC58"
    size = 0x390
    write_size = 2  # 16-bit half-words, each with its own ECC
    flags = {"fsn-copy": 1 << 16, "fsn-ignore": 1 << 17,
             "emu-key-blank": 1 << 18, "boot-mode-unchecked": 1 << 19,
             "cgu-unchecked": 1 << 20, "dmc-unchecked": 1 << 21}
    exclusive = [("fsn-copy", "fsn-ignore")]

    # name: (offset, bytes, kind); kind: data, value, counter, readonly
    fields = {
        "huk": (0x000, 32, "data"),
        "DTCP_key_ecc": (0x020, 160, "data"),
        "DTCP_key_cont": (0x0C0, 40, "data"),
        "DTCP_key_dev": (0x0E8, 128, "data"),
        "pvt_128key0": (0x168, 16, "data"),
        "pvt_128key1": (0x178, 16, "data"),
        "pvt_128key2": (0x188, 16, "data"),
        "pvt_128key3": (0x198, 16, "data"),
        "ek": (0x1A8, 32, "data"),
        "secure_emu_key": (0x1C8, 16, "data"),
        "public_key0": (0x200, 64, "data"),
        "public_key1": (0x240, 64, "data"),
        "boot_info": (0x280, 64, "data"),
        "antiroll_nv_cntr": (0x2C0, 64, "counter"),
        "gp1": (0x300, 64, "data"),
        "bootModeDisable": (0x340, 4, "value"),
        "preboot_ddr_cfg": (0x344, 48, "data"),
        "stageID": (0x374, 8, "data"),
        "fsn": (0x380, 16, "readonly"),
    }
    # A count is the rollback ID of the boot streams that still boot,
    # at most 31 (HRM, "Secure Boot Image Attributes")
    counter_max = 31
    # The ADSP-SC58x is programmed through its boot ROM, not an OTP library
    library = None

    # The debug key, and its 32-bit words: OpenOCD's USERKEY0-3,
    # TAPC_SDBGKEY0-3
    userkey_fields = {"secure_emu_key": 4}

    # Value fields: the byte of the field that holds the 8-bit value
    value_byte = {"bootModeDisable": 0}

    # One-word fields with named bit-fields: field -> name -> (bit, width)
    bitfields = {}

    # Fields that hold adi_signtool keys, and the key file format
    key_files = {
        "public_key0": "ecdsa224-public",
        "public_key1": "ecdsa224-public",
        "pvt_128key0": "aes128",
        "pvt_128key1": "aes128",
        "pvt_128key2": "aes128",
        "pvt_128key3": "aes128",
    }

    # Bytes U-Boot never writes: (offset, bytes, why)
    guards = [
        (0x2BC, 4,
         "boot_info word 15 holds otpTiming, the OTP read timing override"),
        (0x37A, 2, "reserved half-word after stageID"),
    ]

    # bootModeDisable bits (HRM "Boot Mode Disable"): bit n-1 = SYS_BMODE n
    boot_modes = {"spi-master": 0, "spi-slave": 1, "linkport": 5, "uart": 6}

    # boot_info sub-fields (ADI_ROM_OTP_BOOT_INFO, cdefSC58x_rom.h), as
    # bit-fields of the structure's 32-bit words: group -> name ->
    # (word, bit, width). The tool packs them and stores the words
    # little-endian, i.e. as the bytes the OTP holds.
    boot_info = {
        "cgu": {
            "ctl_WEN": (0, 0, 1), "div_WEN": (0, 1, 1),
            "div_DSEL": (0, 3, 5), "div_CSEL": (0, 8, 5),
            "div_S0SEL": (0, 13, 3), "div_SYSSEL": (0, 16, 5),
            "div_S1SEL": (0, 21, 3), "div_OSEL": (0, 24, 7),
            "ctl_DF": (0, 31, 1),
            "ctl_MSEL": (1, 0, 7), "auto_disable": (1, 7, 1),
            "clkoutsel_USBCLKSEL": (1, 8, 6),
            "clkoutsel_CLKOUTSEL": (1, 14, 5), "clkoutsel_WEN": (1, 19, 1),
            "oscwctl0_WEN": (2, 0, 1), "oscwctl0_HODF": (2, 1, 6),
            "oscwctl0_HODEN": (2, 7, 1), "oscwctl0_CNGEN": (2, 8, 1),
            "oscwctl0_BOUF": (2, 9, 5), "oscwctl0_BOUEN": (2, 14, 1),
            "oscwctl0_FAULTEN": (2, 15, 1), "oscwctl0_MONDIS": (2, 16, 1),
            "oscwctl0_FAULTPINDIS": (2, 17, 1),
            "oscwctl1_WEN": (2, 18, 1), "oscwctl1_HODF": (2, 19, 6),
            "oscwctl1_HODEN": (2, 25, 1), "oscwctl1_CNGEN": (2, 26, 1),
            "oscwctl1_BOUF": (2, 27, 5), "oscwctl1_BOUEN": (3, 0, 1),
            "oscwctl1_FAULTEN": (3, 1, 1), "oscwctl1_MONDIS": (3, 2, 1),
            "oscwctl1_FAULTPINDIS": (3, 3, 1),
        },
        "bcmd": {
            "spiMasterBootCmd": (4, 0, 32), "spiSlaveBootCmd": (5, 0, 32),
            "lpBootCmd": (6, 0, 32), "uartBootCmd": (7, 0, 32),
        },
        "bcfg": {
            "cacheDis": (8, 0, 1), "decryptOnlyEn": (8, 16, 1),
            "cacheDisInv": (9, 0, 1), "decryptOnlyInv": (9, 16, 1),
            "pubkey0Inv": (10, 0, 1), "pubkey1Inv": (10, 16, 1),
            "privkey0Inv": (11, 0, 1), "privkey1Inv": (11, 16, 1),
            "privkey2Inv": (12, 0, 1), "privkey3Inv": (12, 16, 1),
            "dmcEn": (13, 0, 1), "dmcInv": (13, 16, 1),
        },
        "val14": {"val14": (14, 0, 32)},
    }


class SocSC84x:
    """ADSP-SC84x OTP layout (drivers/misc/adsp-otp-sc84x.c)"""

    name = "sc84x"
    soc_id = 0x34384353  # "SC84"
    size = 0x378
    write_size = 2  # 16-bit half-words, each with its own ECC
    flags = {"emu-key-blank": 1 << 18, "boot-mode-unchecked": 1 << 19,
             "cgu-unchecked": 1 << 20, "dmc-unchecked": 1 << 21,
             "public-key-blank": 1 << 22, "xspi-unchecked": 1 << 23,
             "wdt-unchecked": 1 << 24}
    exclusive = []

    # name: (offset, bytes, kind); kind: data, value, counter, readonly
    fields = {
        "xspi_phy_cfg": (0x03C, 16, "data"),
        "xspi1_phy_cfg": (0x04C, 16, "data"),
        "huk": (0x05C, 32, "data"),
        "rkek": (0x07C, 16, "data"),
        "dek": (0x08C, 16, "data"),
        "oem_public_key": (0x09C, 64, "data"),
        "pvt_128key0": (0x0DC, 16, "data"),
        "pvt_128key1": (0x0EC, 16, "data"),
        "pvt_128key2": (0x0FC, 16, "data"),
        "pvt_128key3": (0x10C, 16, "data"),
        "ek": (0x11C, 32, "data"),
        "secure_emu_key0": (0x13C, 32, "data"),
        "secure_emu_key1": (0x15C, 32, "data"),
        "xspi_sram_phytrain_cfg": (0x1CC, 4, "data"),
        "emu_key_disable": (0x1D0, 4, "data"),
        "public_key0": (0x1D4, 64, "data"),
        "public_key1": (0x214, 64, "data"),
        "watchdog_count": (0x254, 4, "data"),
        "boot_info": (0x25C, 136, "data"),
        "antiroll_nv_cntr": (0x2E4, 64, "counter"),
        "gp1": (0x324, 40, "data"),
        "bootModeDisable": (0x34C, 4, "value"),
        "xspi_sram_config": (0x350, 32, "data"),
        "stageID": (0x370, 8, "data"),
    }
    # The maximum of the counter is reported by the OTP library
    counter_max = None
    # The OTP library that a buffer carries: the family in its file name
    # (LIB_FILE), and the instruction set that the library is built for
    # (ADSP_OTP_LIB_ARCH_*)
    library = ("sc84x", LIB_ARCH_ARM64)

    # The debug keys, and their 32-bit words: OpenOCD's USERKEY0-7
    userkey_fields = {"secure_emu_key0": 8, "secure_emu_key1": 8}

    # bootModeDisable is the top byte of its word, where the OTP service
    # reads it
    value_byte = {"bootModeDisable": 3}

    # emu_key0_disable and emu_key1_disable share a word
    bitfields = {
        "emu_key_disable": {"emu_key0_disable": (0, 16),
                            "emu_key1_disable": (16, 16)},
    }

    # Fields that hold adi_signtool keys, and the key file format:
    # ECDSA-224 or ECDSA-256 (data sheet, "Cryptographic Hardware
    # Accelerators")
    key_files = {
        "public_key0": "ecdsa-public",
        "public_key1": "ecdsa-public",
        "pvt_128key0": "aes128",
        "pvt_128key1": "aes128",
        "pvt_128key2": "aes128",
        "pvt_128key3": "aes128",
    }

    # Bytes U-Boot never writes: (offset, bytes, why)
    guards = [
        (0x2E0, 4,
         "boot_info word 33 holds otpTiming, the OTP read timing override"),
        (0x376, 2, "reserved half-word after stageID"),
    ]

    # bootModeDisable bits: bit n-1 = SYS_BMODE n (data sheet "Boot Modes")
    boot_modes = {"spi-flash": 0, "spi-host": 1, "uart": 2,
                  "ext-linkport": 3, "xspi0": 4, "emmc": 5, "xspi1": 6,
                  "linkport": 7}

    # boot_info sub-fields (ROM_OTP_<name> in cdefSC84x_rom_otpLayout.h;
    # ADI_OTP_BOOT_CGU_INFO and ADI_OTP_BOOT_CDU_INFO in CCES's
    # services/otp/adi_otp_v1.h), as bit-fields of its 32-bit words: group
    # -> name -> (word, bit, width)
    @staticmethod
    def _cgu(word):
        return {
            "ctl_WEN": (word, 0, 1), "div_WEN": (word, 1, 1),
            "div_DSEL": (word, 3, 5), "div_CSEL": (word, 8, 5),
            "div_S0SEL": (word, 13, 3), "div_SYSSEL": (word, 16, 5),
            "div_S1SEL": (word, 21, 3), "div_OSEL": (word, 24, 7),
            "ctl_DF": (word, 31, 1),
            "ctl_MSEL": (word + 1, 0, 7), "ctl_S0SELEXEN": (word + 1, 7, 1),
            "ctl_S1SELEXEN": (word + 1, 8, 1),
            "auto_disable": (word + 1, 9, 1),
            "clkoutsel_CLKOUTSEL": (word + 1, 10, 5),
            "clkoutsel_WEN": (word + 1, 15, 1),
            "divex_S0SELEX": (word + 1, 16, 8),
            "divex_S1SELEX": (word + 1, 24, 8),
        }

    @staticmethod
    def _cdu(word):
        cdu = {"cfg_wen": (word, 0, 1), "cfg_clkin": (word, 1, 1)}
        for n in range(15):
            w, bit = (word, 2 + 3 * n) if n < 10 else (word + 1, 3 * (n - 10))
            cdu[f"cfg{n}_clk_en"] = (w, bit, 1)
            cdu[f"cfg{n}_clk_sel"] = (w, bit + 1, 2)
        return cdu

    boot_info = {
        "cgu0": _cgu.__func__(0),
        "cgu1": _cgu.__func__(3),
        "cdu": _cdu.__func__(6),
        "flash": {
            "flashStartAddress": (8, 0, 32),
            "altflashStartAddress": (9, 0, 32),
        },
        "bcmd": {
            "spiMasterBootCmd": (10, 0, 32), "xspiMasterBootCmd": (11, 0, 32),
            "xspiMasterBootCmd1": (12, 0, 32),
            "xspi1MasterBootCmd": (13, 0, 32),
            "xspi1MasterBootCmd1": (14, 0, 32),
            "emmcMasterBootCmd0": (15, 0, 32),
            "emmcMasterBootCmd1": (16, 0, 32),
            "emmcSDBootCmd0": (17, 0, 32), "emmcSDBootCmd1": (18, 0, 32),
            "spiSlaveBootCmd": (19, 0, 32), "lpddrBootCmd": (20, 0, 32),
            "uartBootCmd": (21, 0, 32), "altSlaveBootCmd": (22, 0, 32),
        },
        "bcfg": {
            "pubkey0Inv": (23, 0, 1), "pubkey1Inv": (23, 16, 1),
            "privkey0Inv": (24, 0, 1), "privkey1Inv": (24, 16, 1),
            "privkey2Inv": (25, 0, 1), "privkey3Inv": (25, 16, 1),
            "dmcDis": (26, 0, 1), "dmcInv": (26, 16, 1),
            "xspisramEn": (27, 0, 1), "xspisramInv": (27, 16, 1),
            "wdtDis": (28, 0, 1), "wdtResetEn": (28, 16, 1),
            "altMstrBootEn": (29, 0, 1), "altMstrBootDis": (29, 16, 1),
            "altSlaveBootEn": (30, 0, 1), "altSlaveBootDis": (30, 16, 1),
            "benchmark_En": (31, 0, 1), "fastcguDis": (31, 16, 1),
            "dmcDecDis": (32, 0, 1), "secBootHSMDis": (32, 16, 16),
        },
    }


class SocSC594:
    """OTP layout of the ADSP-SC594 family (ADSP-SC591/SC592/SC594)

    See drivers/misc/adsp-otp-sc59x.c.
    """

    name = "sc594"
    soc_id = 0x34393553  # "S594"
    size = 0x390
    write_size = 2  # 16-bit half-words, each with its own ECC
    flags = {"emu-key-blank": 1 << 18, "boot-mode-unchecked": 1 << 19,
             "cgu-unchecked": 1 << 20, "dmc-unchecked": 1 << 21,
             "public-key-blank": 1 << 22,
             "autodetect-unchecked": 1 << 25}
    exclusive = []

    # name: (offset, bytes, kind); kind: data, value, counter, readonly
    fields = {
        "huk": (0x05C, 32, "data"),
        "rkek": (0x07C, 16, "data"),
        "dek": (0x08C, 16, "data"),
        "oem_public_key": (0x09C, 64, "data"),
        "pvt_128key0": (0x0DC, 16, "data"),
        "pvt_128key1": (0x0EC, 16, "data"),
        "pvt_128key2": (0x0FC, 16, "data"),
        "pvt_128key3": (0x10C, 16, "data"),
        "ek": (0x11C, 32, "data"),
        "secure_emu_key0": (0x13C, 16, "data"),
        "secure_emu_key1": (0x14C, 16, "data"),
        "emu_key_disable": (0x1D4, 4, "data"),
        "public_key0": (0x1D8, 64, "data"),
        "public_key1": (0x218, 64, "data"),
        "boot_info": (0x278, 72, "data"),
        "antiroll_nv_cntr": (0x2C0, 64, "counter"),
        "gp1": (0x300, 64, "data"),
        "bootModeDisable": (0x340, 4, "value"),
        "preboot_ddr_cfg": (0x344, 48, "data"),
        "stageID": (0x374, 8, "data"),
        "fsn": (0x380, 16, "readonly"),
    }
    # A count is the rollback ID of the boot streams that still boot,
    # at most 31 (HRM, "Secure Boot Image Attributes"); the OTP
    # library may report a lower maximum
    counter_max = 31
    # The OTP library that a buffer carries, and its instruction set
    library = ("sc594", LIB_ARCH_ARM)

    # The debug keys, and their 32-bit words: OpenOCD's USERKEY0-3
    userkey_fields = {"secure_emu_key0": 4, "secure_emu_key1": 4}

    # bootModeDisable is the top byte of its word (HRM OTP layout)
    value_byte = {"bootModeDisable": 3}

    # emu_key0_disable and emu_key1_disable share a word
    bitfields = {
        "emu_key_disable": {"emu_key0_disable": (0, 16),
                            "emu_key1_disable": (16, 16)},
    }

    # Fields that hold adi_signtool keys, and the key file format:
    # ECDSA-224 or ECDSA-256 (HRM, "Integrity and Authenticity
    # Protection")
    key_files = {
        "public_key0": "ecdsa-public",
        "public_key1": "ecdsa-public",
        "pvt_128key0": "aes128",
        "pvt_128key1": "aes128",
        "pvt_128key2": "aes128",
        "pvt_128key3": "aes128",
    }

    # Bytes U-Boot never writes: (offset, bytes, why)
    guards = [
        (0x2B8, 8, "the last two words of boot_info are reserved and "
                   "otpTiming, the OTP read timing override"),
        (0x37A, 2, "reserved half-word after stageID"),
    ]

    # bootModeDisable bits: bit n-1 = SYS_BMODE n (HRM "Boot Mode Disable")
    boot_modes = {"spi-master": 0, "spi-slave": 1, "uart": 2, "linkport": 3,
                  "ospi-master": 4}

    # boot_info sub-fields (ADI_ROM_OTP_BOOT_INFO in cdefSC59x_rom.h, with
    # the names of ROM_OTP_<name> in cdefSC594_family_rom_otpLayout.h),
    # as bit-fields of its 32-bit words: group -> name -> (word, bit, width)
    boot_info = {
        "cgu": {
            "ctl_WEN": (0, 0, 1), "div_WEN": (0, 1, 1), "div_DSEL": (0, 3, 5),
            "div_CSEL": (0, 8, 5), "div_S0SEL": (0, 13, 3),
            "div_SYSSEL": (0, 16, 5), "div_S1SEL": (0, 21, 3),
            "div_OSEL": (0, 24, 7), "ctl_DF": (0, 31, 1),
            "ctl_MSEL": (1, 0, 7), "auto_disable": (1, 7, 1),
            "clkoutsel_CLKOUTSEL": (1, 14, 5), "clkoutsel_WEN": (1, 19, 1),
            "oscwctl0_WEN": (2, 0, 1), "oscwctl0_HODF": (2, 1, 6),
            "oscwctl0_HODEN": (2, 7, 1), "oscwctl0_CNGEN": (2, 8, 1),
            "oscwctl0_BOUF": (2, 9, 5), "oscwctl0_BOUEN": (2, 14, 1),
            "oscwctl0_FAULTEN": (2, 15, 1), "oscwctl0_MONDIS": (2, 16, 1),
            "oscwctl0_FAULTPINDIS": (2, 17, 1), "oscwctl1_WEN": (3, 0, 1),
            "oscwctl1_HODF": (3, 1, 6), "oscwctl1_HODEN": (3, 7, 1),
            "oscwctl1_CNGEN": (3, 8, 1), "oscwctl1_BOUF": (3, 9, 5),
            "oscwctl1_BOUEN": (3, 14, 1), "oscwctl1_FAULTEN": (3, 15, 1),
            "oscwctl1_MONDIS": (3, 16, 1), "oscwctl1_FAULTPINDIS": (3, 17, 1),
        },
        "flash": {"flashStartAddress": (4, 0, 32)},
        "bcmd": {
            "spiMasterBootCmd": (5, 0, 32), "spiSlaveBootCmd": (6, 0, 32),
            "lpBootCmd": (7, 0, 32), "uartBootCmd": (8, 0, 32),
            "ospiMasterBootCmd": (9, 0, 32),
        },
        "rdcr": {
            "readTiming": (10, 0, 4), "writeTiming": (10, 4, 4),
            "sampleEdgeSelection": (10, 8, 1), "loopbackEnable": (10, 9, 1),
        },
        "bcfg": {
            "lockMonitor": (11, 0, 1), "pubkey0Inv": (12, 0, 1),
            "pubkey1Inv": (12, 16, 1), "privkey0Inv": (13, 0, 1),
            "privkey1Inv": (13, 16, 1), "privkey2Inv": (14, 0, 1),
            "privkey3Inv": (14, 16, 1), "dmcEn": (15, 0, 1),
            "dmcInv": (15, 16, 1),
        },
    }


class SocSC598:
    """OTP layout of the ADSP-SC598 family (ADSP-SC595/SC596/SC598)

    See drivers/misc/adsp-otp-sc59x.c.
    """

    name = "sc598"
    soc_id = 0x38393553  # "S598"
    size = 0x390
    write_size = 2  # 16-bit half-words, each with its own ECC
    flags = {"emu-key-blank": 1 << 18, "boot-mode-unchecked": 1 << 19,
             "cgu-unchecked": 1 << 20, "dmc-unchecked": 1 << 21,
             "public-key-blank": 1 << 22}
    exclusive = []

    # name: (offset, bytes, kind); kind: data, value, counter, readonly
    fields = {
        "huk": (0x05C, 32, "data"),
        "rkek": (0x07C, 16, "data"),
        "dek": (0x08C, 16, "data"),
        "oem_public_key": (0x09C, 64, "data"),
        "pvt_128key0": (0x0DC, 16, "data"),
        "pvt_128key1": (0x0EC, 16, "data"),
        "pvt_128key2": (0x0FC, 16, "data"),
        "pvt_128key3": (0x10C, 16, "data"),
        "ek": (0x11C, 32, "data"),
        "secure_emu_key0": (0x13C, 16, "data"),
        "secure_emu_key1": (0x14C, 16, "data"),
        "emu_key_disable": (0x1D4, 4, "data"),
        "public_key0": (0x1D8, 64, "data"),
        "public_key1": (0x218, 64, "data"),
        "boot_info": (0x268, 88, "data"),
        "antiroll_nv_cntr": (0x2C0, 64, "counter"),
        "gp1": (0x300, 64, "data"),
        "bootModeDisable": (0x340, 4, "value"),
        "preboot_ddr_cfg": (0x344, 48, "data"),
        "stageID": (0x374, 8, "data"),
        "fsn": (0x380, 16, "readonly"),
    }
    # A count is the rollback ID of the boot streams that still boot,
    # at most 31 (HRM, "Secure Boot Image Attributes"); the OTP
    # library may report a lower maximum
    counter_max = 31
    # The OTP library that a buffer carries, and its instruction set
    library = ("sc598", LIB_ARCH_ARM64)

    # The debug keys, and their 32-bit words: OpenOCD's USERKEY0-3
    userkey_fields = {"secure_emu_key0": 4, "secure_emu_key1": 4}

    # bootModeDisable is the top byte of its word (HRM OTP layout)
    value_byte = {"bootModeDisable": 3}

    # emu_key0_disable and emu_key1_disable share a word
    bitfields = {
        "emu_key_disable": {"emu_key0_disable": (0, 16),
                            "emu_key1_disable": (16, 16)},
    }

    # Fields that hold adi_signtool keys, and the key file format:
    # ECDSA-224 or ECDSA-256 (HRM, "Integrity and Authenticity
    # Protection")
    key_files = {
        "public_key0": "ecdsa-public",
        "public_key1": "ecdsa-public",
        "pvt_128key0": "aes128",
        "pvt_128key1": "aes128",
        "pvt_128key2": "aes128",
        "pvt_128key3": "aes128",
    }

    # Bytes U-Boot never writes: (offset, bytes, why)
    guards = [
        (0x2B8, 8, "the last two words of boot_info are reserved and "
                   "otpTiming, the OTP read timing override"),
        (0x37A, 2, "reserved half-word after stageID"),
    ]

    # bootModeDisable bits: bit n-1 = SYS_BMODE n (HRM "Boot Mode Disable")
    boot_modes = {"spi-master": 0, "spi-slave": 1, "uart": 2, "linkport": 3,
                  "ospi-master": 4, "emmc": 5}

    # boot_info sub-fields (ADI_ROM_OTP_BOOT_INFO in cdefSC59x_rom.h, with
    # the names of ROM_OTP_<name> in cdefSC598_family_rom_otpLayout.h),
    # as bit-fields of its 32-bit words: group -> name -> (word, bit, width)
    boot_info = {
        "cgu": {
            "ctl_WEN": (0, 0, 1), "div_WEN": (0, 1, 1), "div_DSEL": (0, 3, 5),
            "div_CSEL": (0, 8, 5), "div_S0SEL": (0, 13, 3),
            "div_SYSSEL": (0, 16, 5), "div_S1SEL": (0, 21, 3),
            "div_OSEL": (0, 24, 7), "ctl_DF": (0, 31, 1),
            "ctl_MSEL": (1, 0, 7), "ctl_S1SELEXEN": (1, 8, 1),
            "auto_disable": (1, 9, 1), "clkoutsel_CLKOUTSEL": (1, 10, 5),
            "clkoutsel_WEN": (1, 15, 1), "divex_S1SELEX": (1, 24, 8),
            "oscwctl0_WEN": (2, 0, 1), "oscwctl0_HODF": (2, 1, 6),
            "oscwctl0_HODEN": (2, 7, 1), "oscwctl0_CNGEN": (2, 8, 1),
            "oscwctl0_BOUF": (2, 9, 5), "oscwctl0_BOUEN": (2, 14, 1),
            "oscwctl0_FAULTEN": (2, 15, 1), "oscwctl0_MONDIS": (2, 16, 1),
            "oscwctl0_FAULTPINDIS": (2, 17, 1), "oscwctl1_WEN": (3, 0, 1),
            "oscwctl1_HODF": (3, 1, 6), "oscwctl1_HODEN": (3, 7, 1),
            "oscwctl1_CNGEN": (3, 8, 1), "oscwctl1_BOUF": (3, 9, 5),
            "oscwctl1_BOUEN": (3, 14, 1), "oscwctl1_FAULTEN": (3, 15, 1),
            "oscwctl1_MONDIS": (3, 16, 1), "oscwctl1_FAULTPINDIS": (3, 17, 1),
        },
        "flash": {"flashStartAddress": (4, 0, 32)},
        "bcmd": {
            "spiFlashBootCmd": (5, 0, 32), "spiHostBootCmd": (6, 0, 32),
            "lpBootCmd": (7, 0, 32), "uartBootCmd": (8, 0, 32),
            # HRM table 11-3 calls these two ospiHostBootCmd and
            # emmcHostBootCmd
            "ospiFlashBootCmd": (9, 0, 32), "emmcBootCmd": (10, 0, 32),
            "emmcStartAddress": (11, 0, 32), "lpddrBootCmd": (12, 0, 32),
        },
        "rdcr": {
            "readTiming": (13, 0, 4), "writeTiming": (13, 4, 4),
            "sampleEdgeSelection": (13, 8, 1), "loopbackEnable": (13, 9, 1),
        },
        "bcfg": {
            "lockMonitor": (14, 0, 1), "dstCompare": (14, 16, 1),
            "pubkey0Inv": (15, 0, 1), "pubkey1Inv": (15, 16, 1),
            "privkey0Inv": (16, 0, 1), "privkey1Inv": (16, 16, 1),
            "privkey2Inv": (17, 0, 1), "privkey3Inv": (17, 16, 1),
            "dmcEn": (18, 0, 1), "dmcInv": (18, 16, 1),
            "dmcDecDis": (19, 0, 1),
        },
    }


class SocNoKeys:
    """For raw entries: files are taken as plain bytes"""

    key_files = {}


SOCS = {"sc58x": SocSC58x, "sc589": SocSC58x, "sc584": SocSC58x,
        "sc84x": SocSC84x, "sc846": SocSC84x,
        "sc594": SocSC594, "sc598": SocSC598}


class SpecError(Exception):
    """An error in a description, a file or a buffer"""


def check_spec(spec):
    """Check the JSON types of the top level of a description"""
    if not isinstance(spec, dict):
        raise SpecError("the description is not a JSON object")
    for key, kind, what in (("flags", list, "a list of flag names"),
                            ("fields", dict, "an object of fields"),
                            ("raw", list, "a list of entries")):
        if key in spec and not isinstance(spec[key], kind):
            raise SpecError(f"{key}: expected {what}")
    for name in spec.get("flags", []):
        if not isinstance(name, str):
            raise SpecError(f"flags: {name!r} is not a flag name")


def parse_int(val, what):
    """Convert a JSON number, boolean or string to an integer"""
    if isinstance(val, bool):
        return int(val)
    if isinstance(val, int):
        return val
    if isinstance(val, str):
        try:
            return int(val, 0)
        except ValueError:
            pass
    raise SpecError(f"{what}: not an integer: {val!r}")


def parse_bytes(val, what):
    """An array of bytes, in OTP address order (lowest address first)"""
    if not isinstance(val, list):
        raise SpecError(f"{what}: data must be an array of bytes, lowest "
                        f"address first (e.g. [\"0x01\", \"0x02\"])")
    out = bytearray()
    for i, byte in enumerate(val):
        byte = parse_int(byte, f"{what}[{i}]")
        if not 0 <= byte <= 0xFF:
            raise SpecError(f"{what}[{i}]: {byte} is not a byte (0-255)")
        out.append(byte)
    return bytes(out)


def check_units(soc, what, offset, data):
    """Data must start at, and be a whole number of, write units"""
    if not data:
        raise SpecError(f"{what}: no data")
    if offset % soc.write_size or len(data) % soc.write_size:
        raise SpecError(f"{what}: {len(data)} bytes at offset 0x{offset:x}: "
                        f"the {soc.name} writes {soc.write_size}-byte units, "
                        f"so the offset and the length must be multiples of "
                        f"{soc.write_size}")


def pack_boot_info(soc, spec):
    """Pack the named sub-fields of boot_info into its bytes"""
    words = [0] * (soc.fields["boot_info"][1] // 4)
    for group, members in spec.items():
        if group not in soc.boot_info:
            raise SpecError(f"boot_info: unknown group {group!r} "
                            f"(one of {', '.join(soc.boot_info)})")
        if group == "val14" and not isinstance(members, dict):
            members = {"val14": members}
        if not isinstance(members, dict):
            raise SpecError(f"boot_info.{group}: expected an object")
        for name, value in members.items():
            layout = soc.boot_info[group].get(name)
            if layout is None:
                raise SpecError(f"boot_info.{group}: unknown field {name!r}")
            word, bit, width = layout
            value = parse_int(value, f"boot_info.{group}.{name}")
            if not 0 <= value < (1 << width):
                raise SpecError(f"boot_info.{group}.{name}: {value} does "
                                f"not fit in {width} bits")
            words[word] |= value << bit
    return struct.pack(f"<{len(words)}I", *words)


def pack_bitfields(soc, name, spec):
    """A one-word field given as its named bit-fields"""
    word = 0
    for member, value in spec.items():
        layout = soc.bitfields[name].get(member)
        if layout is None:
            raise SpecError(f"{name}: unknown field {member!r} (one of "
                            f"{', '.join(soc.bitfields[name])})")
        bit, width = layout
        value = parse_int(value, f"{name}.{member}")
        if not 0 <= value < (1 << width):
            raise SpecError(f"{name}.{member}: {value} does not fit in "
                            f"{width} bits")
        word |= value << bit
    return struct.pack("<I", word)


# The curves of adi_signtool's keys, by the size of the public key Qx || Qy
# in bytes: (name, p, b), with a = -3. secp224r1 (NIST P-224) for ecdsa224
# and secp256r1 (NIST P-256) for ecdsa256.
CURVES = {
    56: ("secp224r1", 2**224 - 2**96 + 1,
         0xB4050A850C04B3ABF54132565044B0B7D7BFD8BA270B39432355FFB4),
    64: ("secp256r1", 2**256 - 2**224 + 2**192 + 2**96 - 1,
         0x5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B),
}


def read_signtool_public_key(path, name, sizes=(56,)):
    """Read an ECDSA public key from an adi_signtool file

    The file is the binary (-type BLKey) or the C header (-type BLKeyC)
    output of "adi_signtool getkey". The key must have one of the @sizes in
    bytes (56: ECDSA-224, 64: ECDSA-256). Returns the key as Qx || Qy
    (big-endian numbers), which is the form in which the boot ROM of the
    ADSP-SC58x reads it from the OTP, and which is assumed for the other
    families.
    """
    with open(path, "rb") as f:
        raw = f.read()

    if len(raw) in sizes:
        key = raw
    elif raw.startswith(b"\x30") and len(raw) > 64:
        raise SpecError(f"{name}: {path} looks like a DER keypair, which "
                        f"holds the private key; extract the public key with "
                        f"'adi_signtool getkey -type BLKey -key {path} "
                        f"-outfile pubkey.bin'")
    elif len(raw) in CURVES:
        raise SpecError(f"{name}: {path} is {len(raw)} bytes, an "
                        f"ECDSA-{len(raw) * 4} key, which this SoC does not "
                        f"support")
    else:
        try:
            text = raw.decode("ascii")
        except UnicodeDecodeError:
            raise SpecError(f"{name}: {path} is {len(raw)} bytes, not an "
                            f"ECDSA public key") from None
        key = parse_signtool_header(text, path, name, sizes)

    curve, prime, b = CURVES[len(key)]
    x = int.from_bytes(key[:len(key) // 2], "big")
    y = int.from_bytes(key[len(key) // 2:], "big")
    if not (0 < x < prime and 0 < y < prime) or \
            (y * y - (x * x * x - 3 * x + b)) % prime:
        raise SpecError(f"{name}: {path} is not a {curve} public key "
                        f"(wrong file, or bytes reordered)")
    return key


def parse_signtool_header(text, path, name, sizes=(56,)):
    """Return the bytes of the uint8_t array in a C header

    The header is the output of "adi_signtool getkey -type BLKeyC".
    """
    import re

    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    match = re.search(r"uint8_t\s+\w+\s*\[\s*\]\s*=\s*\{([^}]*)\}", text)
    if not match:
        raise SpecError(f"{name}: {path} is neither a binary public key nor "
                        f"an adi_signtool BLKeyC header")
    values = [v.strip() for v in match.group(1).split(",") if v.strip()]
    try:
        key = bytes(int(v, 0) for v in values)
    except ValueError:
        raise SpecError(f"{name}: {path}: bad byte in the key array") from None
    if len(key) not in sizes:
        raise SpecError(f"{name}: {path} holds {len(key)} bytes, not an "
                        f"ECDSA public key of "
                        f"{' or '.join(str(n) for n in sizes)} bytes")
    return key


def pack_userkey(name, value, nwords):
    """Convert a debug key to the bytes that the OTP holds

    The key is given as the @nwords 32-bit values that a debugger presents
    (USERKEY0, ... in OpenOCD). The boot ROM of the ADSP-SC58x loads OTP
    word n into TAPC_SDBGKEYn, so each value is stored little-endian, in
    order. The same is assumed for the families that are programmed
    through an OTP library.
    """
    if set(value) != {"userkey"}:
        raise SpecError(f"{name}: expected {{\"userkey\": [{nwords} values]}}")
    words = value["userkey"]
    if not isinstance(words, list) or len(words) != nwords:
        raise SpecError(f"{name}: userkey is {nwords} 32-bit values, "
                        f"USERKEY0 first")
    key = b""
    for i, word in enumerate(words):
        word = parse_int(word, f"{name}.userkey[{i}]")
        if not 0 <= word <= 0xFFFFFFFF:
            raise SpecError(f"{name}.userkey[{i}]: not a 32-bit value")
        key += struct.pack("<I", word)
    if not any(key):
        raise SpecError(f"{name}: an all-zero debug key is a debugger's "
                        f"default; leave the field out instead")
    return key


def read_aes128_key(path, name):
    """An AES-128 key file, as adi_signtool's -enckey and -wrapkey take it"""
    with open(path, "rb") as f:
        key = f.read()
    if len(key) != 16:
        raise SpecError(f"{name}: {path} is {len(key)} bytes; an AES-128 "
                        f"key file is 16 bytes")
    if not any(key):
        raise SpecError(f"{name}: {path} is all zeros")
    return key


def read_file(soc, name, path, base):
    """The bytes for a field from a file, checked if it is a key"""
    import os

    path = os.path.join(base, path)
    kind = soc.key_files.get(name)
    try:
        if kind == "ecdsa224-public":
            return read_signtool_public_key(path, name)
        if kind == "ecdsa-public":
            return read_signtool_public_key(path, name, sizes=(56, 64))
        if kind == "aes128":
            return read_aes128_key(path, name)
        with open(path, "rb") as f:
            return f.read()
    except OSError as err:
        raise SpecError(f"{name}: {err}") from None


def field_entries(soc, name, value, base="."):
    """Entries for one named field: [(type, offset, data)]"""
    if name not in soc.fields:
        raise SpecError(f"unknown field {name!r} (see 'fields')")
    offset, size, kind = soc.fields[name]

    if kind == "readonly":
        raise SpecError(f"{name} is read-only")
    if kind == "counter":
        target = parse_int(value, name)
        counter_max = 0xFFFFFFFF if soc.counter_max is None else \
            soc.counter_max
        if not 0 <= target <= counter_max:
            raise SpecError(f"{name}: {target} is not in 0..{counter_max}")
        return [(ENTRY_COUNTER, offset, struct.pack("<I", target))]
    if kind == "value":
        if isinstance(value, list):
            mask = 0
            for mode in value:
                if mode not in soc.boot_modes:
                    raise SpecError(f"{name}: unknown boot mode {mode!r} "
                                    f"(one of {', '.join(soc.boot_modes)})")
                mask |= 1 << soc.boot_modes[mode]
            value = mask
        value = parse_int(value, name)
        if not 0 <= value <= 0xFF:
            raise SpecError(f"{name}: {value} is not an 8-bit value")
        # The value is one byte of the field: write the unit it is in
        byte = soc.value_byte[name]
        unit = byte - byte % soc.write_size
        data = bytearray(soc.write_size)
        data[byte - unit] = value
        return [(ENTRY_DATA, offset + unit, bytes(data))]

    rel = 0
    if name in soc.userkey_fields and isinstance(value, dict) and \
            "userkey" in value:
        data = pack_userkey(name, value, soc.userkey_fields[name])
        # With a single debug key, all ones loads none (ADSP-SC58x HRM)
        if len(soc.userkey_fields) == 1 and data == b"\xff" * len(data):
            print(f"warning: {name} is all ones: the boot ROM loads no debug "
                  f"key, so a locked part has no debug access",
                  file=sys.stderr)
    elif name == "boot_info" and isinstance(value, dict) and \
            "data" not in value:
        data = pack_boot_info(soc, value)
    elif name in soc.bitfields and isinstance(value, dict) and \
            "data" not in value:
        data = pack_bitfields(soc, name, value)
    elif isinstance(value, dict):
        keys = set(value)
        if keys - {"offset", "data", "file"} or \
                len(keys & {"data", "file"}) != 1:
            raise SpecError(f"{name}: expected {{\"offset\": N, \"data\": "
                            f"[bytes]}} or {{\"offset\": N, \"file\": "
                            f"\"path\"}}")
        rel = parse_int(value.get("offset", 0), f"{name}.offset")
        if "file" in value:
            if name in soc.key_files and rel:
                raise SpecError(f"{name}: a key file is written from the "
                                f"start of the field, without an offset")
            data = read_file(soc, name, value["file"], base)
        else:
            data = parse_bytes(value["data"], name)
    else:
        data = parse_bytes(value, name)

    check_units(soc, name, rel, data)
    if rel < 0 or rel + len(data) > size:
        raise SpecError(f"{name}: {len(data)} bytes at +{rel} exceed the "
                        f"field's {size} bytes")
    return [(ENTRY_DATA, offset + rel, data)]


def library_version(version):
    """Format the version of an OTP library as major.minor.patch"""
    return f"{version >> 16}.{version >> 8 & 0xFF}.{version & 0xFF}"


def check_library(lib, what):
    """Check the format and the ABI of an OTP library

    U-Boot makes the same checks. The caller checks the SoC and the
    instruction set. Returns (soc_id, arch, version, abi, info), where info
    is the build information of the library as a list of lines.
    """
    if len(lib) <= LIB_HDR_SIZE or len(lib) % 4:
        raise SpecError(f"{what}: not an OTP library (size {len(lib)})")
    (magic, abi_major, abi_minor, soc_id, arch, version, size,
     info_offset) = struct.unpack_from(LIB_HDR_FMT, lib)
    if magic != LIB_MAGIC:
        raise SpecError(f"{what}: not an OTP library (bad magic)")
    if abi_major != LIB_ABI_MAJOR:
        raise SpecError(f"{what}: ABI {abi_major}.{abi_minor}, not "
                        f"{LIB_ABI_MAJOR}.x")
    if size != len(lib):
        raise SpecError(f"{what}: the file has {len(lib)} bytes, but its "
                        f"header states {size}")
    # The code of the library lies between the header and the build
    # information
    if info_offset <= LIB_HDR_SIZE or info_offset > size or info_offset % 4:
        raise SpecError(f"{what}: the build information is at a bad offset "
                        f"({info_offset})")
    info = bytes(lib[info_offset:]).rstrip(b"\0").decode("ascii", "replace")
    return soc_id, arch, version, (abi_major, abi_minor), info.splitlines()


def describe_library(lib, what):
    """Describe an OTP library, as a list of lines

    The first line gives the version, the SoC family, the instruction set,
    the ABI and the size. The other lines are the build information of the
    library and the SHA-256 of the whole library, which identifies it.
    """
    soc_id, arch, version, abi, info = check_library(lib, what)
    lib_soc = next((s.name for s in SOCS.values() if s.soc_id == soc_id),
                   f"0x{soc_id:08x}")
    return ([f"{library_version(version)} for {lib_soc} "
             f"({LIB_ARCHS.get(arch, arch)}), ABI {abi[0]}.{abi[1]}, "
             f"{len(lib)} bytes"] + info +
            [f"sha256={hashlib.sha256(lib).hexdigest()}"])


def find_library(soc, library=None, library_dir=None):
    """Find the OTP library for a buffer for @soc

    Returns (path, bytes), or None if the SoC is not programmed through a
    library. The library is the file @library if it is given. Otherwise it
    is the file LIB_FILE in @library_dir or, if that is not given either,
    in the directory named by $ADSP_OTP_LIB_DIR.
    """
    import os

    if soc.library is None:
        if library:
            raise SpecError(f"the {soc.name} is not programmed through an "
                            f"OTP library")
        return None
    family, arch = soc.library

    if library:
        path = library
    else:
        # There is no default directory: the user chooses the library
        name = LIB_FILE.format(family)
        directory = library_dir or os.environ.get(LIB_DIR_ENV)
        if not directory:
            raise SpecError(
                f"the {soc.name} is programmed through an OTP library: give "
                f"the directory that contains {name} with --library-dir or "
                f"in ${LIB_DIR_ENV}, or the file with --library")
        path = os.path.join(directory, name)
        if not os.path.isfile(path):
            raise SpecError(f"the OTP library of the {soc.name} was not "
                            f"found: {path}")

    try:
        with open(path, "rb") as f:
            lib = f.read()
    except OSError as err:
        raise SpecError(f"OTP library: {err}") from None
    soc_id, lib_arch, _, _, _ = check_library(lib, path)
    if soc_id != soc.soc_id or lib_arch != arch:
        raise SpecError(f"{path}: this is not the OTP library of the "
                        f"{soc.name} (it has SoC id 0x{soc_id:08x} and is "
                        f"built for {LIB_ARCHS.get(lib_arch, lib_arch)})")
    return path, lib


def check_guards(soc, entries):
    """Refuse data for bytes that U-Boot never writes"""
    for etype, offset, data in entries:
        if etype != ENTRY_DATA:
            continue
        for i, byte in enumerate(data):
            if not byte:
                continue
            pos = offset + i
            for goff, glen, why in soc.guards:
                if goff <= pos < goff + glen:
                    raise SpecError(f"0x{pos:03x} is protected: {why}")


def strip_zero_entries(entries):
    """Drop DATA entries that request nothing (all zero)"""
    return [e for e in entries if e[0] != ENTRY_DATA or any(e[2])]


def build(spec, base=".", library=None):
    """Build the buffer for a description

    @library is the OTP library to add to the buffer, for a SoC that is
    programmed through a library.
    """
    check_spec(spec)
    soc_name = str(spec.get("soc", "")).lower()
    soc = SOCS.get(soc_name)
    if soc is None:
        raise SpecError(f"unknown soc {spec.get('soc')!r} "
                        f"(one of {', '.join(sorted(SOCS))})")

    flags = 0
    names = spec.get("flags", [])
    for name in names:
        if name in CORE_FLAGS:
            flags |= CORE_FLAGS[name]
        elif name in soc.flags:
            flags |= soc.flags[name]
        else:
            known = ", ".join(list(CORE_FLAGS) + list(soc.flags))
            raise SpecError(f"unknown flag {name!r} (one of {known})")
    for group in soc.exclusive:
        if sum(name in names for name in group) > 1:
            raise SpecError(f"flags {' and '.join(group)} are mutually "
                            f"exclusive")

    entries = []
    for name, value in spec.get("fields", {}).items():
        entries += field_entries(soc, name, value, base)
    for i, raw in enumerate(spec.get("raw", [])):
        if not isinstance(raw, dict) or "offset" not in raw or \
                set(raw) - {"offset", "data", "file"} or \
                len(set(raw) & {"data", "file"}) != 1:
            raise SpecError(f"raw[{i}]: expected {{\"offset\": N, \"data\": "
                            f"[bytes]}} or {{\"offset\": N, \"file\": "
                            f"\"path\"}}")
        offset = parse_int(raw["offset"], f"raw[{i}].offset")
        if "file" in raw:
            data = read_file(SocNoKeys, f"raw[{i}]", raw["file"], base)
        else:
            data = parse_bytes(raw["data"], f"raw[{i}].data")
        check_units(soc, f"raw[{i}]", offset, data)
        if offset < 0 or offset + len(data) > soc.size:
            raise SpecError(f"raw[{i}]: 0x{offset:x}+{len(data)} is outside "
                            f"the OTP area (0x{soc.size:x} bytes)")
        entries.append((ENTRY_DATA, offset, data))
    unknown = set(spec) - {"soc", "flags", "fields", "raw"}
    if unknown:
        raise SpecError(f"unknown keys: {', '.join(sorted(unknown))}")

    entries = strip_zero_entries(entries)
    check_guards(soc, entries)
    if soc.library is not None:
        if library is None:
            raise SpecError(f"the {soc.name} is programmed through an OTP "
                            f"library, which the buffer must contain")
        entries.insert(0, (ENTRY_LIBRARY, 0, library))
    return encode(soc.soc_id, flags, entries)


def encode(soc_id, flags, entries):
    """Encode a buffer: its header, followed by its entries"""
    body = b""
    for etype, offset, data in entries:
        pad = (-len(data)) % 4
        body += struct.pack(ENTRY_FMT, etype, 0, offset, len(data))
        body += data + b"\0" * pad
    total = HDR_SIZE + len(body)
    if total > MAX_SIZE:
        raise SpecError(f"buffer too large ({total} bytes)")
    hdr = struct.pack(HDR_FMT, MAGIC, VERSION, HDR_SIZE, soc_id, flags,
                      total, len(entries), 0, 0)
    crc = zlib.crc32(hdr + body) & 0xFFFFFFFF
    hdr = struct.pack(HDR_FMT, MAGIC, VERSION, HDR_SIZE, soc_id, flags,
                      total, len(entries), crc, 0)
    return hdr + body


def decode(buf):
    """Check a buffer and return (soc, flags, entries)"""
    if len(buf) < HDR_SIZE:
        raise SpecError("too short for a header")
    (magic, version, hdr_size, soc_id, flags, total, count, crc,
     reserved) = struct.unpack_from(HDR_FMT, buf)
    if magic != MAGIC:
        raise SpecError("bad magic")
    if version != VERSION or hdr_size != HDR_SIZE or reserved:
        raise SpecError(f"unsupported version {version} / header size "
                        f"{hdr_size}")
    if total < HDR_SIZE or total > MAX_SIZE or total % 4 or total > len(buf):
        raise SpecError(f"bad total size {total}")
    check = bytearray(buf[:total])
    struct.pack_into("<I", check, 24, 0)
    if zlib.crc32(check) & 0xFFFFFFFF != crc:
        raise SpecError("CRC mismatch")
    soc = next((s for s in SOCS.values() if s.soc_id == soc_id), None)
    if soc is None:
        raise SpecError(f"unknown SoC id 0x{soc_id:08x}")

    entries, pos = [], HDR_SIZE
    for i in range(count):
        if total - pos < ENTRY_SIZE:
            raise SpecError(f"entry {i}: truncated")
        etype, res, offset, length = struct.unpack_from(ENTRY_FMT, buf, pos)
        pos += ENTRY_SIZE
        padded = length + (-length) % 4
        if res or total - pos < padded:
            raise SpecError(f"entry {i}: bad entry")
        entries.append((etype, offset, bytes(buf[pos:pos + length])))
        pos += padded
    if pos != total:
        raise SpecError(f"{total - pos} stray bytes after the last entry")
    return soc, flags, entries


def field_name(soc, offset):
    """Return the name of the field at an OTP offset, for display"""
    for name, (foff, size, _) in soc.fields.items():
        if foff <= offset < foff + size:
            return f"{name}+0x{offset - foff:x}" if offset != foff else name
    return "reserved"


def flag_names(soc, flags):
    """Return the names of the flags that are set, for display"""
    names = [n for n, b in list(CORE_FLAGS.items()) + list(soc.flags.items())
             if flags & b]
    rest = flags & ~sum(list(CORE_FLAGS.values()) + list(soc.flags.values()))
    if rest:
        names.append(f"0x{rest:08x}")
    return ", ".join(names) or "none"


def buffer_field(soc, buf, name):
    """Return the bytes that the buffer @buf requests for field @name"""
    offset, size, _ = soc.fields[name]
    field = bytearray(size)
    for etype, start, data in decode(buf)[2]:
        if etype != ENTRY_DATA:
            continue
        for i, byte in enumerate(data):
            if 0 <= start + i - offset < size:
                field[start + i - offset] |= byte
    return bytes(field)


def loaded_debug_key(soc, buf):
    """Return the debug key field that the boot ROM loads, or None

    Only what the buffer @buf requests is taken into account, not what the
    OTP may hold already. With two keys, the key is the first one, or the
    second one if emu_key0_disable is set; there is none if both disable
    fields are set or if both keys are all ones. U-Boot applies the same
    rules (adsp_otpc_check_emu_key() in drivers/misc/adsp-otp-otpc.c).
    """
    keys = list(soc.userkey_fields)
    if "emu_key_disable" not in soc.fields:
        return keys[0] if keys else None

    value = int.from_bytes(buffer_field(soc, buf, "emu_key_disable"),
                           "little")
    bits = soc.bitfields["emu_key_disable"]

    def disabled(member):
        shift, width = bits[member]
        return (value >> shift) & ((1 << width) - 1)

    if disabled("emu_key0_disable") and disabled("emu_key1_disable"):
        return None
    if all(buffer_field(soc, buf, key) == b"\xff" * soc.fields[key][1]
           for key in keys):
        return None
    return keys[1] if disabled("emu_key0_disable") else keys[0]


def cmd_build(args):
    """Run the "build" command"""
    import os

    with open(args.spec, encoding="utf-8") as f:
        spec = json.load(f)
    check_spec(spec)
    if args.dry_run:
        spec.setdefault("flags", [])
        if "dry-run" not in spec["flags"]:
            spec["flags"].append("dry-run")
    base = os.path.dirname(os.path.abspath(args.spec))
    soc = SOCS.get(str(spec.get("soc", "")).lower())
    found = soc and find_library(soc, args.library, args.library_dir)
    buf = build(spec, base, found[1] if found else None)
    with open(args.output, "wb") as f:
        f.write(buf)
    print(f"{args.output}: {len(buf)} bytes")
    if found:
        print(f"OTP library: {found[0]}")
        for line in describe_library(found[1], found[0]):
            print(f"    {line}")
    loaded = loaded_debug_key(soc, buf)
    keys = list(soc.userkey_fields)
    if len(keys) == 2 and all(buffer_field(soc, buf, key) ==
                              b"\xff" * soc.fields[key][1] for key in keys):
        print("warning: both debug keys are all ones: the boot ROM loads no "
              "debug key, so a locked part has no debug access",
              file=sys.stderr)
    for name in keys:
        value = spec.get("fields", {}).get(name)
        words = value.get("userkey") if isinstance(value, dict) else None
        if not words:
            continue
        # With a single key, all ones loads none; it was warned about
        if len(keys) == 1 and [parse_int(w, "userkey") for w in words] == \
                [0xFFFFFFFF] * len(words):
            continue
        if name != loaded:
            print(f"note: with this buffer, the boot ROM loads "
                  f"{loaded or 'no debug key'}, not {name}")
            continue
        openocd = "; ".join(
            f"set USERKEY{i}_Proc0 0x{parse_int(w, 'userkey'):08x}"
            for i, w in enumerate(words))
        print(f"OpenOCD, to debug the part once locked with {name} (keep "
              f"it secret): -c \"{openocd}\"")
    if args.dry_run:
        print("dry run: U-Boot will check it and report, but program nothing")
    print("U-Boot: load it to <addr>, then: fuse writebuff <addr>")


def cmd_show(args):
    """Run the "show" command"""
    with open(args.buffer, "rb") as f:
        buf = f.read()
    if buf[:4] == struct.pack("<I", LIB_MAGIC):
        lines = describe_library(buf, args.buffer)
        print(f"OTP library: {args.buffer}")
        for line in lines:
            print(f"    {line}")
        return
    soc, flags, entries = decode(buf)
    print(f"SoC {soc.name} (0x{soc.soc_id:08x}), "
          f"flags: {flag_names(soc, flags)}")
    for i, (etype, offset, data) in enumerate(entries):
        if etype == ENTRY_COUNTER and len(data) == 4:
            print(f"  [{i}] COUNTER {field_name(soc, offset)} -> "
                  f"{struct.unpack('<I', data)[0]}")
        elif etype == ENTRY_DATA:
            nonzero = sum(1 for b in data if b)
            print(f"  [{i}] DATA 0x{offset:03x} {field_name(soc, offset)}: "
                  f"{len(data)} bytes, {nonzero} non-zero")
        elif etype == ENTRY_LIBRARY:
            lines = describe_library(data, f"entry {i}")
            print(f"  [{i}] LIBRARY {lines[0]}")
            for line in lines[1:]:
                print(f"        {line}")
        else:
            print(f"  [{i}] type {etype} at 0x{offset:03x}: unknown")


def cmd_fields(args):
    """Run the "fields" command"""
    soc = SOCS[args.soc]
    print(f"{soc.name}: OTP area 0x000-0x{soc.size - 1:03x}, "
          f"{soc.write_size}-byte write units")
    width = max(len(name) for name in soc.fields)
    for name, (offset, size, kind) in soc.fields.items():
        print(f"  0x{offset:03x} {name:{width}} {size:4} bytes  {kind}")
    print("boot_info sub-fields:")
    for group, members in soc.boot_info.items():
        print(f"  {group}: {', '.join(members)}")
    for name, members in soc.bitfields.items():
        print(f"{name} sub-fields: {', '.join(members)}")
    print(f"bootModeDisable names: {', '.join(soc.boot_modes)}")
    print(f"flags: {', '.join(list(CORE_FLAGS) + list(soc.flags))}")


def main(argv=None):
    """Parse the command line and run the command"""
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("build", help="write a buffer from a JSON description")
    p.add_argument("spec")
    p.add_argument("-o", "--output", required=True)
    p.add_argument("--dry-run", action="store_true",
                   help="set the dry-run flag: U-Boot only checks and reports")
    p.add_argument("--library-dir", metavar="DIR",
                   help="the directory that contains the OTP library of "
                        f"the SoC ({LIB_FILE.format('<family>')}); the "
                        f"default is ${LIB_DIR_ENV}")
    p.add_argument("--library", metavar="FILE",
                   help="the OTP library file to use, instead of a "
                        "directory")
    p.set_defaults(func=cmd_build)
    p = sub.add_parser("show", help="decode and check a buffer or an "
                       "OTP library")
    p.add_argument("buffer")
    p.set_defaults(func=cmd_show)
    p = sub.add_parser("fields", help="list the OTP fields")
    p.add_argument("--soc", default="sc58x", choices=sorted(SOCS))
    p.set_defaults(func=cmd_fields)
    args = parser.parse_args(argv)
    try:
        args.func(args)
    except (SpecError, OSError, json.JSONDecodeError) as err:
        print(f"error: {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
