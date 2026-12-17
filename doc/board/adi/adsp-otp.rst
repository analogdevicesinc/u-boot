.. SPDX-License-Identifier: GPL-2.0-or-later

ADSP OTP memory
===============

The ADI ADSP OTP driver (``drivers/misc/adsp-otp*``, ``CONFIG_ADSP_OTP``) reads,
programs and locks the one-time programmable (OTP) memory of Analog Devices
ADSP processors, currently the ADSP-SC58x, the ADSP-SC59x and the
ADSP-SC84x. OTP bits can be changed from 0 to 1 once and never back;
programming and locking are irreversible.

It provides the ``fuse`` commands (``CONFIG_CMD_FUSE``):

============================================  =======================================
``fuse read <bank> <word> [<cnt>]``           read OTP words
``fuse sense <bank> <word> [<cnt>]``          the same (there are no shadow registers)
``fuse cmp <bank> <word> <hex>``              compare an OTP word with a value
``fuse readm <bank> <word> <addr> [<cnt>]``   read OTP words to memory
``fuse prog [-y] <bank> <word> <hex>...``     program words, under the rules below
``fuse writebuff [-y] <addr>``                program a buffer (``CONFIG_CMD_FUSE_WRITEBUFF``)
``fuse override``                             not supported
============================================  =======================================

Bank *n* is the *n*-th ADSP OTP device. These processors have one OTP device,
bank 0. The
``fuse`` command addresses 32-bit words (word = OTP byte offset / 4, with the
offsets of the SoC's OTP layout, see `ADSP-SC58x`_, `ADSP-SC59x`_ and
`ADSP-SC84x`_); a word's value is its 4 bytes taken as a little-endian
number. Reserved words read as 0. This is only how the generic command
addresses the OTP: programming works in the SoC's write units (16-bit
half-words on every SoC so far), and ``fuse prog`` only programs the
non-zero units of the word it is given.

On the ADSP-SC59x and the ADSP-SC84x, programming requires the OTP
library that a buffer carries (see `The OTP library`_). ``fuse prog`` is
therefore not supported on these parts, and ``fuse read`` shows the
anti-rollback counter in the encoding in which the OTP stores it.

``fuse writebuff`` is the way to provision a part: one buffer describes
everything to program, and, optionally, locking the part for secure boot.
Nothing is programmed unless the whole buffer is valid and the result is
safe (see `Rules`_).

Typical use, with a buffer built by ``tools/adsp_otp_buf.py`` (see `Tool`_)::

    $ tools/adsp_otp_buf.py build provision.json -o check.bin --dry-run
    $ tools/adsp_otp_buf.py build provision.json -o provision.bin

    => fuse read 0 0 0xe4                  # current content
    => tftp ${loadaddr} check.bin
    => fuse writebuff -y ${loadaddr}       # checks and reports, programs nothing
    => tftp ${loadaddr} provision.bin
    => fuse writebuff ${loadaddr}          # asks for confirmation, then programs
    => reset

``fuse writebuff`` asks for confirmation before it looks at the buffer, so it
asks for a dry run too; ``-y`` skips the question, which is only safe for a
buffer known to be a dry run. The OTP area is 0xe4 words on the ADSP-SC58x
and the ADSP-SC59x, and 0xde words on the ADSP-SC84x.

Buffer format
-------------

All values are little-endian. A buffer is a header followed by entries
(``include/adsp_otp.h``). Its address must be a multiple of 4.

Header (32 bytes):

======  =====  ===============  =========================================
Offset  Size   Name             Value
======  =====  ===============  =========================================
0x00    4      ``magic``        0x50544f41 ("AOTP")
0x04    2      ``version``      1
0x06    2      ``hdr_size``     32
0x08    4      ``soc_id``       the SoC family, for example 0x38354353
                                ("SC58"); the ids are defined in
                                ``include/adsp_otp.h``
0x0c    4      ``flags``        see below
0x10    4      ``total_size``   whole buffer in bytes, header included,
                                a multiple of 4, at most 64 KiB
0x14    4      ``num_entries``  number of entries
0x18    4      ``crc32``        CRC-32 (as zlib's ``crc32()``) of
                                ``total_size`` bytes with this field 0
0x1c    4      ``reserved``     0
======  =====  ===============  =========================================

Each entry (12 bytes, followed by ``length`` bytes of data, padded with zeros
to a multiple of 4 bytes):

======  =====  ============  =================================================
Offset  Size   Name          Value
======  =====  ============  =================================================
0x00    2      ``type``      1: DATA, 2: COUNTER, 3: LIBRARY
0x02    2      ``reserved``  0
0x04    4      ``offset``    DATA: OTP byte offset, a multiple of the
                             write size. COUNTER: offset of the counter
                             field. LIBRARY: 0
0x08    4      ``length``    DATA: number of data bytes, a non-zero
                             multiple of the write size. COUNTER: 4.
                             LIBRARY: size of the library
======  =====  ============  =================================================

* **DATA** requests bytes at an OTP offset, in OTP address order: the
  first data byte goes to ``offset``, the next to ``offset + 1``, and so on.
  ``offset`` and ``length`` must be multiples of the SoC's write size, the
  unit the OTP is programmed in (2 bytes, a 16-bit half-word, on every
  supported family). An entry may cover part of a field, a whole field or
  several fields. Write units that are zero request nothing, so fields can be left
  out or filled in part.
* **COUNTER** requests a counter value (a ``__le32``), e.g. the
  anti-rollback counter, which the OTP stores in an encoding of its own.
* **LIBRARY** carries the OTP library of the SoC family, for the families
  whose OTP is programmed through a library (see `The OTP library`_). The
  data of the entry is the library binary, unchanged. A buffer contains at
  most one LIBRARY entry, at any position among its entries. A buffer for
  such a family is refused if it has no LIBRARY entry, and a buffer for any
  other family is refused if it has one.

The entries must end exactly at ``total_size``. Unknown versions, flags,
entry types and non-zero reserved fields are rejected, so that a buffer
meant for a newer format is never half understood.

Flags:

=========  ====================  ==============================================
Bit        Name                  Meaning
=========  ====================  ==============================================
0          LOCK                  lock the part, last, after everything else has
                                 been programmed and verified
1          DRY_RUN               check and report what would be done, program
                                 nothing
2-15                             reserved, 0
16-31                            SoC specific (`Locking`_ for the ADSP-SC58x,
                                 `ADSP-SC59x`_, `ADSP-SC84x`_)
=========  ====================  ==============================================

Rules
-----

Every request (buffer or ``fuse prog``) is checked as a whole, against the
part's current OTP content, before anything is programmed:

* The device must not be read-only: a device whose device tree node has the
  ``read-only`` property of the NVMEM binding is only read, and every
  request is refused, a dry run included. The ADSP device trees do not set
  the property.
* The part must be open: not locked, not "unlocked" (failure analysis), and
  its lock not programmed (it takes effect at the next reset).
* The OTP is programmed in write units (16-bit half-words, each with its
  own ECC, on every supported family), and each unit can be programmed
  once.
  For each requested unit: 0 or equal to the current value is skipped;
  otherwise the current value must be blank (0), or the request fails
  (``-EEXIST``). A request repeated after succeeding changes nothing.
* Requested units must lie in writable fields, outside the SoC's guarded
  bytes; counters only through COUNTER entries, which only count up. Two
  entries may not request different values for a unit.
* Value fields (e.g. ``bootModeDisable``) must stay in range.
* The SoC's rules for the content after the request must hold, e.g. that the
  part still boots, and, with LOCK, that secure boot has what it needs.

Then the SoC programs the request in the order it needs (on every supported
family field by field, each read back before the next, then the counter), the
whole OTP area is read back and compared with the expected content, and
only then, with LOCK, is the part locked. An error while programming stops
the request: fields programmed before stay programmed and the failing one
may be partly programmed; read the OTP before deciding what to do next. A
failure is reported where it is detected, with its cause, and then as
``programming the OTP failed``, ``verifying the OTP failed`` or
``locking the part failed``. If locking fails, the lock may already be
programmed.
Diagnostics name fields and byte offsets, never the content of data fields,
since they may hold keys (counts and clock register values are shown).

ADSP-SC58x
----------

The write size is 2 bytes: each 16-bit half-word has its own ECC. All OTP
access goes through the boot ROM API (``otp_get()``,
``otp_get_data()``, ``otp_pgm()``, ``otp_lock()``, ``otp_cfg()``), which
implements the OTP's redundancy and ECC scheme. U-Boot calls it through
typed function pointers to the ROM's jump table (``adi_sc58x_rom_otp_api``,
a ``struct adsp_rom_otp_api`` in ``include/adsp_rom.h``, defined in
``arch/arm/mach-sc5xx/sc58x.c``) with its 1:1
translation table; only the ROM's section is made executable, for each call
(``adsp_rom_enter()``, ``adsp_rom_exit()``, ``arch/arm/mach-sc5xx/rom.c``). The
device tree node follows the Linux
binding (``doc/device-tree-bindings/nvmem/adi,adsp-otp.yaml``); its
``adi,rcu`` phandle gives the Reset Control Unit, and the CGU registers come
from the ``adi,sc58x-clocks`` node.

OTP area (offsets as ``ROM_OTP_<name>`` in CCES ``cdefSC58x_rom_otpLayout.h``):

=====  ======================  =====  =============================================
Off.   Field                   Bytes  Notes
=====  ======================  =====  =============================================
0x000  ``huk``                 32
0x020  ``DTCP_key_ecc``        160
0x0c0  ``DTCP_key_cont``       40
0x0e8  ``DTCP_key_dev``        128
0x168  ``pvt_128key0``-``3``   4x16   0x168, 0x178, 0x188, 0x198
0x1a8  ``ek``                  32
0x1c8  ``secure_emu_key``      16     debug key of a locked part
0x1d8                                 reserved
0x200  ``public_key0``         64
0x240  ``public_key1``         64
0x280  ``boot_info``           64     ``ADI_ROM_OTP_BOOT_INFO``; word 15 guarded
0x2c0  ``antiroll_nv_cntr``    64     counter 0-31, COUNTER entries only
0x300  ``gp1``                 64
0x340  ``bootModeDisable``     4      8-bit value in the low byte
0x344  ``preboot_ddr_cfg``     48
0x374  ``stageID``             8      48 bits; the half-word at 0x37a is guarded
0x37c                                 reserved
0x380  ``fsn``                 16     factory serial number, read-only
=====  ======================  =====  =============================================

``bootModeDisable`` is the low byte of the word at 0x340: CCES gives it as
that word (``ROM_OTP_bootModeDisable``) and as an 8-bit value in
``otp_data``; the HRM's layout table shows byte 0x343. ``antiroll_nv_cntr``
reads raw (``fuse read``); a COUNTER entry sets its value. The value is at
most 31, the highest rollback ID of a boot stream (HRM, "Secure Boot Image
Attributes"): with a higher count, no boot stream boots.

Boot safety
~~~~~~~~~~~

Requests are refused if they could leave the part unable to boot. The
boot mode, clock and DMC rules can each be turned off with a SoC flag,
``BOOT_MODE_UNCHECKED``, ``CGU_UNCHECKED`` and ``DMC_UNCHECKED``, for
settings verified some other way; a setting that does not work can then
keep the part from ever booting again.

* ``boot_info`` word 15 (0x2bc-0x2bf) is never written: it holds
  ``otpTiming``, the OTP read timing override (``ROM_OTP_otpTiming`` in
  CCES); a wrong value makes the OTP, and so the boot, fail.
* ``bootModeDisable`` may not disable the boot mode the part boots in
  (``RCU0_STAT.BMODE``; its bit disables that boot mode), and the boot
  command of that mode (its word among ``boot_info`` words 4-7, the boot
  commands) may not be changed, since it cannot be tested from U-Boot. With ``SYS_BMODE`` = 0 (no boot, e.g. JTAG)
  neither may be written.
* Preboot clock settings (``boot_info`` words 0-3) must equal the registers
  the running system uses (``CGU0_CTL``, ``CGU0_DIV``, ``CGU0_CLKOUTSEL``,
  ``CGU0/1_OSCWDCTL``, compared on the bits the preboot sets): only settings
  known to work are written. To program other clocks, boot U-Boot with them
  first (an SPL whose ``CONFIG_CGU0_*`` settings are the ones wanted), or
  set ``CGU_UNCHECKED``.
* The preboot DMC configuration may not be enabled (``dmcEn``), nor changed
  while enabled: it cannot be validated from U-Boot, and the ROM is limited to
  a 300 MHz DCLK with it (anomaly 20000073). ``preboot_ddr_cfg`` can be
  written while it is not enabled; ``dmcInv`` can always be set.

Locking
~~~~~~~

A locked part only boots secure boot streams, authenticated with one key,
chosen as EE-366 and EE-384 describe: the first public key not
invalidated in ``boot_info`` (``pubkey0Inv``, ``pubkey1Inv``) or, with
``decryptOnlyEn`` set and not invalidated, the first private key not
invalidated (``privkey0Inv``-``privkey3Inv``). LOCK is refused unless that key
is programmed, in the OTP or in the same buffer.

A locked part cannot read its factory serial number (anomaly 20000108); the
workaround is to store it in OTP that stays readable. LOCK is refused unless
``gp1`` holds the serial number (at any word offset), with two mutually
exclusive SoC flags, ``FSN_COPY`` and ``FSN_IGNORE``.

A locked part only grants secure debug access to a debugger that presents
the debug key (HRM, boot ROM chapter, "Secure Debug Access"). On every boot
of a locked part the ROM loads ``secure_emu_key`` into
``TAPC_SDBGKEY0``-``3``, OTP word *n* (0x1c8 + 4 *n*, little-endian) into
``TAPC_SDBGKEYn``, and sets the key valid; it loads nothing if all of the key
is ones. A debugger presents its key as four 32-bit values: in OpenOCD
``USERKEY0``-``3`` (set as ``USERKEYn_Proc<n>``; 0 by default in
``target/adspsc58x.cfg``; shifted in by ``target/adspsc5xx.tcl``), with
``USERKEYn`` matching ``TAPC_SDBGKEYn``. So:

* a blank ``secure_emu_key`` is a debug key of all zeros, the debuggers'
  default (OpenOCD's ``USERKEY0``-``3`` default to 0): anyone could debug the
  locked part. LOCK is refused unless the ``EMU_KEY_BLANK`` flag is set;
* all ones loads no key: the locked part has no debug access unless the
  application loads a key (the HRM's CAUTION in "Secure Debug Access"). U-Boot
  warns.

SoC flags:

======  =======================  ===========================================
Bit     Name                     Meaning
======  =======================  ===========================================
16      ``FSN_COPY``             copy the serial number to the first blank
                                 16-byte slot of ``gp1`` (0x300, 0x310, ...)
                                 unless it is there already
17      ``FSN_IGNORE``           lock without the serial number in ``gp1``
18      ``EMU_KEY_BLANK``        lock with a blank ``secure_emu_key``, i.e.
                                 the all-zero debug key
19      ``BOOT_MODE_UNCHECKED``  no boot mode rule: ``bootModeDisable`` and
                                 the boot commands are written as requested
20      ``CGU_UNCHECKED``        no clock rule: ``boot_info`` clock settings
                                 may differ from the running system's
21      ``DMC_UNCHECKED``        no DMC rule: ``dmcEn`` and
                                 ``preboot_ddr_cfg`` are written as requested
======  =======================  ===========================================

U-Boot cannot check that the boot streams are signed for that key, nor that
they do without init blocks (not supported on a locked part), nor their
rollback ID against ``antiroll_nv_cntr``: verify secure boot before locking.

Other cores
~~~~~~~~~~~

Simultaneous OTP accesses by several cores can hang a core (anomaly
20000084). The SHARC+ cores run code of their own once the ARM boot ROM has
released them (the ROM's idle loop, a boot stream's application or one started
by U-Boot), so before every OTP access, reads and dry runs included, they are
held in reset, with the HRM's core reset sequence; the next reset releases
them. The first such access prints ``Holding SHARC+ core N in reset`` for each
core, with its software vector register ``RCU_SVECTn``, the address at which
the core starts. A buffer that is refused for its header, its CRC or a
``read-only`` node, and probing the device, do not access the OTP and leave
the cores running.

ROM behaviour and anomalies
~~~~~~~~~~~~~~~~~~~~~~~~~~~

* 20000039, the OTP API does not report OTP errors: ``OTPC_STAT.ADDRERR`` and
  ``OTPC_PMC_STAT[5:4]`` are checked after every ROM call.
* The ROM waits for the programming controller (PMC) without a timeout: before
  every programming call ``otp_cfg()`` reconfigures the OTPC and the PMC must
  be idle.
* ``otp_pgm()`` always also handles the anti-rollback counter, and fails if
  the count it is given is below the current one: the current count is
  passed unless the counter is being advanced.
* 20000129, a leaky bit makes a programmed half-word read back as 0 (not in
  the published anomaly list; CCES ``adi/sys/SC5xx_anomaly_macros_rtl.h``
  lists it for the ADSP-SC58x): every field is read back after programming.
* 20000082, unaligned half-word reads of non-cacheable memory: the driver only
  makes 32-bit accesses to the OTPC and the ROM reads the OTP itself.
* 20000003, SPU MMR access faults: the driver does not use ``SPU_SECURECHK``;
  U-Boot runs as a secure master.

ADSP-SC59x and ADSP-SC84x
-------------------------

The OTP of these parts is programmed through their OTP controller (OTPC).
The programming procedure is not published: the Hardware Reference Manuals
refer to the OTP service of the Analog Devices system services for CCES
(``services/otp``, the "SSLDD OTP library"), which is distributed as a
binary. The boot ROM cannot be used either. Its programming functions are
not published for the ADSP-SC598 family and the ADSP-SC84x, and they must
not be used on the ADSP-SC594 family (anomaly 20000129: they fail to program
a 16-bit unit that has a leaky bit).

For this reason, the driver (``drivers/misc/adsp-otp-otpc.c``) does not
program these parts itself. The programming is done by an OTP library that
the buffer carries (see `The OTP library`_). The driver implements
everything that is public: the OTP layout, the rules about what may be
programmed, and the verification that the programmed data reads back
correctly.

Reading does not require a library. The driver reads the OTP at the address
at which it is memory-mapped (``ROM_OTP_BASE_ADDR`` in the CCES headers).
This requires the OTPC to be in read mode; otherwise the driver does not
read. ``fuse read``, ``fuse cmp`` and ``fuse readm`` work in this way, and
they show the
anti-rollback counter in the encoding in which the OTP stores it. Nothing
can be programmed without a library, so ``fuse prog`` is not supported on
these parts.

The driver itself only reads three OTPC registers: ``OTPC_CTL``, to check
that the OTPC is in read mode, ``OTPC_STAT`` and ``OTPC_SECU_STATE``. They
are defined in the CCES device headers (``sys/ADSP-SC594.h``,
``sys/ADSP-SC598.h`` and ``sys/ADSP-SC84x.h``), and the last two are also
described in the Hardware Reference Manuals. The device tree node provides
the address of the OTPC registers
(``doc/device-tree-bindings/nvmem/adi,adsp-otp.yaml``). The address at which
the OTP is memory-mapped is part of the family data in the driver.

The OTP and the OTPC are secure resources: an access from the non-secure
state causes a bus error. On the 32-bit ADSP-SC594 family, U-Boot runs in
the secure state. On the 64-bit parts, the driver only probes if U-Boot
proper runs at EL3. This is the case when SPL starts U-Boot directly, but
not when TF-A starts it.

The OTP library
~~~~~~~~~~~~~~~

The OTP library is a small position-independent binary from Analog Devices.
There is one library for each SoC family: ``adsp-uboot-otp-lib-sc594.bin``
(ADSP-SC591, SC592, SC594), ``adsp-uboot-otp-lib-sc598.bin`` (ADSP-SC595,
SC596, SC598) and ``adsp-uboot-otp-lib-sc84x.bin`` (ADSP-SC844, SC846). A
library contains only the parts of OTP programming that are not published.
It provides functions that read the OTP, program it, read and advance the
anti-rollback counter, lock the part, and report whether the lock has been
programmed. Its interface is defined in ``include/adsp_otp_lib.h``. Analog
Devices distributes the libraries as binaries. Neither the binaries nor
their sources are part of U-Boot.

A buffer for these parts carries the library in a LIBRARY entry, which
``tools/adsp_otp_buf.py`` adds automatically (see `Tool`_). For each buffer,
the driver does the following:

* It checks the header of the library: the magic number, the ABI major
  version (a later minor version only adds functions), the SoC family, the
  instruction set (ARMv7-A for the ADSP-SC594 family, AArch64 for the
  others) and the size. It also refuses a library that is older than the
  minimum version that the driver requires for the family.
* It copies the library from the buffer into its own memory, writes the
  copy from the data cache to memory and invalidates the instruction cache,
  so that the copy is what the processor executes.
* It calls ``init()``, which is the first code after the header and which
  returns the functions of the library to the driver.
* It uses the library for every operation that the buffer requests,
  including reads, and discards it when the buffer has been processed.

The library has no data of its own. The driver passes it the mapped
addresses of the OTPC and of the OTP, a function that returns the time, and
a function that services the watchdog. When an operation fails, the library
reports the status of the OTPC to the driver.

The library runs with the same privileges as U-Boot, and the driver does not
authenticate it. Only pass a buffer to ``fuse writebuff`` if its library is
known to come from Analog Devices.

A library ends with its build information: the commit that it was built
from, whether the source had been modified since that commit, and the
versions of the compiler and the linker. The driver does not use it. The
buffer tool prints it, together with the SHA-256 of the library, which
identifies the binary (see `Tool`_).

The library reports the maximum value of the anti-rollback counter, and a
request for a higher count is refused. With LOCK, the library programs the
lock, which takes effect at the next reset. Until then, the library reports
that the lock is programmed, and the driver refuses further requests. A part
whose ``OTPC_SECU_STATE.PARTLOCK`` field indicates neither an open nor a
locked part is also refused.

Boot configuration
~~~~~~~~~~~~~~~~~~

The boot ROM applies the boot configuration on every boot, before any
application code runs. A setting that does not work can therefore
permanently prevent the part from booting. Unlike on the ADSP-SC58x, the
driver does not try to validate these settings. Instead, each group of
settings is refused unless the request carries the corresponding
``*_UNCHECKED`` flag, with which the user takes responsibility for the
settings (see the tables of each family). Everything in the OTP area is boot
configuration, except the keys, the key invalidation bits in ``boot_info``,
``emu_key_disable``, the counter, ``gp1`` and ``stageID``. ``otpTiming``,
the OTP read timing override in the last word of ``boot_info``, is never
written, regardless of the flags: it overrides the timing with which the
OTP is read, and the OTP service has no function that programs it.

Conditions for locking
~~~~~~~~~~~~~~~~~~~~~~

A locked part only boots secure boot streams. The section "Security Mode
Configuration" of the Hardware Reference Manuals lists the steps: program
the public key, the decryption key (if the application is encrypted) and the
debug key, then set the lock. LOCK is refused unless both of the following
conditions are met:

* The public key that secure boot uses for authentication is programmed,
  either already in the OTP or by the same buffer. This key is
  ``public_key0``, or ``public_key1`` if ``pubkey0Inv`` is set. LOCK is
  refused if both keys are invalidated. The ``PUBLIC_KEY_BLANK`` flag allows
  locking without a public key, for secure boot that does not use one:
  decrypt-only boot streams (BLx) and, on the ADSP-SC84x, HSM-assisted
  secure boot. The keys for HSM-assisted secure boot are stored in the OTP
  of the HSM, which this driver cannot access.
* The debug key that the boot ROM loads is not blank. On every boot of a
  locked part, the boot ROM loads a debug key into the ``TAPC_SDBGKEYn``
  registers. The ADSP-SC59x manuals ("Secure Debug Key Processing") state
  that the key is ``secure_emu_key0``, or ``secure_emu_key1`` if
  ``emu_key0_disable`` is not 0, and that no key is loaded if both
  ``emu_key0_disable`` and ``emu_key1_disable`` are not 0, or if both keys
  are all ones. In that case, the locked part has no debug access unless
  the application loads a key, and U-Boot prints a warning. The table in
  that section lists both keys as valid if both disable fields are not 0,
  which contradicts its caution; the driver follows the caution. A disable
  field disables its key if it is not 0, as the manuals state; the OTP
  service only tests bit 0 of the field. The ADSP-SC84x manual does not
  describe the debug keys. The OTP service programs ``secure_emu_key1``
  only once ``emu_key0_disable`` is set, on both families, so the driver
  applies the same rules to the ADSP-SC84x. A debugger presents its key as
  32-bit values (``USERKEYn`` in OpenOCD), which are 0 by default. A blank
  key is therefore an all-zero debug key, which is the default of the
  debuggers, and anyone could debug the locked part. For this reason,
  locking with a blank debug key requires the ``EMU_KEY_BLANK`` flag.

The failure analysis enable bit is not supported. It is only intended for a
locked part that is returned to ADI, and it prevents an open part from
booting. U-Boot cannot check that the boot streams are signed with the
programmed key, and it cannot check their rollback ID against
``antiroll_nv_cntr``. Verify secure boot before locking.

ADSP-SC59x
~~~~~~~~~~

The ADSP-SC59x consists of two families: the 32-bit ADSP-SC594 family
(ADSP-SC591/SC592/SC594, buffer SoC id "S594") and the 64-bit ADSP-SC598
family (ADSP-SC595/SC596/SC598, buffer SoC id "S598"). Their OTP layouts are
identical except for ``boot_info``. A buffer is built for one of the two
families.

OTP area (offsets as ``ROM_OTP_<name>`` in CCES
``cdefSC594_family_rom_otpLayout.h`` and
``cdefSC598_family_rom_otpLayout.h``):

=====  ======================  =====  =====================================
Off.   Field                   Bytes  Notes
=====  ======================  =====  =====================================
0x000                                 reserved for ADI; reads as 0, not
                                      writable
0x05c  ``huk``                 32
0x07c  ``rkek``                16
0x08c  ``dek``                 16
0x09c  ``oem_public_key``      64
0x0dc  ``pvt_128key0``-``3``   4x16   0x0dc, 0x0ec, 0x0fc, 0x10c
0x11c  ``ek``                  32
0x13c  ``secure_emu_key0``     16     debug key of a locked part
0x14c  ``secure_emu_key1``     16     the debug key that is used if
                                      ``emu_key0_disable`` is set
0x15c                                 reserved
0x1d4  ``emu_key_disable``     4      ``emu_key0_disable`` (low half-word)
                                      and ``emu_key1_disable``
0x1d8  ``public_key0``         64
0x218  ``public_key1``         64
0x258                                 reserved
0x268  ``boot_info``           88     ADSP-SC598 family: 22 words
0x278  ``boot_info``           72     ADSP-SC594 family: 18 words
0x2c0  ``antiroll_nv_cntr``    64     counter 0-31, COUNTER entries only
0x300  ``gp1``                 64
0x340  ``bootModeDisable``     4      8-bit value in the top byte (0x343)
0x344  ``preboot_ddr_cfg``     48     boot configuration (DMC)
0x374  ``stageID``             8      48 bits; the half-word at 0x37a is
                                      guarded
0x37c                                 reserved
0x380  ``fsn``                 16     factory serial number, read-only
=====  ======================  =====  =====================================

The words of ``boot_info`` (``ADI_ROM_OTP_BOOT_INFO`` in CCES
``cdefSC59x_rom.h``) in each family:

======  ======  =======================================  ==================
SC594   SC598   Content                                  Boot configuration
======  ======  =======================================  ==================
0-3     0-3     ``cgu`` settings                         clocks
4       4       ``flashStartAddress``                    boot mode
5-9     5-12    the boot commands; ``emmcStartAddress``  boot mode
10      13      ``ospi_read_data_capture``               boot mode
11      14      ``lockMonitor``; ``dstCompare`` (high    boot mode
                half-word, ADSP-SC598 family)
12      15      ``pubkey0Inv``, ``pubkey1Inv``           no
13-14   16-17   ``privkey0Inv``-``privkey3Inv``          no
15      18      ``dmcEn``, ``dmcInv``                    DMC
none    19      ``dmcDecDis``                            DMC
16      20      reserved                                 never written
17      21      ``otpTiming``                            never written
======  ======  =======================================  ==================

The anti-rollback counter is limited to 31, the highest rollback ID of a
boot stream (HRM, "Secure Boot Image Attributes"), or to the lower maximum
that the OTP library reports.

``bootModeDisable`` bit *n* - 1 disables ``SYS_BMODE`` *n*: SPI master (1),
SPI slave (2), UART (3), link port (4), OSPI master (5) and, on the
ADSP-SC598 family, eMMC (6).

======  ========================  ==========================================
Bit     Name                      Meaning
======  ========================  ==========================================
16-17                             reserved, 0
18      ``EMU_KEY_BLANK``         lock with a blank debug key, i.e. the
                                  all-zero debug key
19      ``BOOT_MODE_UNCHECKED``   program boot mode settings:
                                  ``bootModeDisable``, ``flashStartAddress``,
                                  the boot commands,
                                  ``ospi_read_data_capture``, ``lockMonitor``
                                  and ``dstCompare``
20      ``CGU_UNCHECKED``         program clock settings: ``cgu``
21      ``DMC_UNCHECKED``         program DMC settings: ``dmcEn``,
                                  ``dmcInv``, ``dmcDecDis`` and
                                  ``preboot_ddr_cfg``
22      ``PUBLIC_KEY_BLANK``      lock without a public key
25      ``AUTODETECT_UNCHECKED``  ADSP-SC594 family: lock even if a flash
                                  boot mode detects its device
                                  automatically (anomaly 20000110)
======  ========================  ==========================================

Anomalies:

* 20000129 (ADSP-SC594 family): the OTP write functions of the boot ROM fail
  to program a 16-bit unit that has a leaky bit. The driver does not use
  them.
* 20000110 (ADSP-SC594 family): a locked part does not authenticate a boot
  stream from SPI or OSPI flash if the boot mode detects the flash device
  automatically, which is the default. Any boot stream then boots. LOCK is
  therefore refused unless each of the two boot modes is disabled in
  ``bootModeDisable`` or has a boot command in the OTP with
  ``ROM_BCMD_NOAUTO`` (bit 6) set, or unless the ``AUTODETECT_UNCHECKED``
  flag is set. A boot command is boot configuration: test it with the boot
  ROM API before programming it into the OTP (HRM, "Boot Command
  Customization").
* 20000124 (both families): the boot ROM cannot initialise the DMC from the
  OTP. ``dmcEn`` and the DMC settings require ``DMC_UNCHECKED``.
* 20000113 (ADSP-SC594 family): UART3 boot requires ``ROM_BCMD_NOAUTO``.
  20000120 (ADSP-SC598 family): eMMC boot requires a boot command for safe
  boot from the user area. Both workarounds are boot commands, which are
  boot configuration.

Secure boot uses ECDSA-224 or ECDSA-256 keys: a boot stream selects the
curve with its "ECDSA Type" attribute (0x80000003), as the Hardware
Reference Manuals describe ("Integrity and Authenticity Protection").

ADSP-SC84x
~~~~~~~~~~

OTP area (offsets as ``ROM_OTP_<name>`` in CCES ``cdefSC84x_rom_otpLayout.h``):

=====  ==========================  =====  ====================================
Off.   Field                       Bytes  Notes
=====  ==========================  =====  ====================================
0x000                                     reserved for ADI; reads as 0, not
                                          writable
0x03c  ``xspi_phy_cfg``            16     boot configuration (xSPI)
0x04c  ``xspi1_phy_cfg``           16     boot configuration (xSPI)
0x05c  ``huk``                     32
0x07c  ``rkek``                    16
0x08c  ``dek``                     16
0x09c  ``oem_public_key``          64
0x0dc  ``pvt_128key0``-``3``       4x16   0x0dc, 0x0ec, 0x0fc, 0x10c
0x11c  ``ek``                      32
0x13c  ``secure_emu_key0``         32     debug key of a locked part
0x15c  ``secure_emu_key1``         32     the debug key that is used if
                                          ``emu_key0_disable`` is set
0x17c                                     reserved
0x1cc  ``xspi_sram_phytrain_cfg``  4      boot configuration (xSPI)
0x1d0  ``emu_key_disable``         4      ``emu_key0_disable`` (low
                                          half-word) and ``emu_key1_disable``
0x1d4  ``public_key0``             64
0x214  ``public_key1``             64
0x254  ``watchdog_count``          4      boot configuration (watchdog)
0x258                                     reserved
0x25c  ``boot_info``               136    see below; word 33 guarded
0x2e4  ``antiroll_nv_cntr``        64     counter, COUNTER entries only
0x324  ``gp1``                     40
0x34c  ``bootModeDisable``         4      8-bit value in the top byte (0x34f)
0x350  ``xspi_sram_config``        32     boot configuration (xSPI)
0x370  ``stageID``                 8      48 bits; the half-word at 0x376 is
                                          guarded
=====  ==========================  =====  ====================================

The area ends at 0x378. It does not include the OTP of the Hardware Security
Module (HSM), which the HSM manages itself.

``boot_info`` (34 words; ``ADI_OTP_BOOT_CGU_INFO`` and
``ADI_OTP_BOOT_CDU_INFO`` in CCES ``services/otp/adi_otp_v1.h``,
``ADI_ROM_OTP_BOOT_CMD_INFO`` and ``ADI_ROM_OTP_BOOT_CFG`` in
``cdefSC84x_rom.h``):

======  ==========================================  ====================
Words   Content                                     Boot configuration
======  ==========================================  ====================
0-7     ``cgu0``, ``cgu1`` and ``cdu`` settings     clocks
8-9     ``flashStartAddress``,                      boot mode
        ``altflashStartAddress``
10-22   the boot commands                           boot mode
23-25   ``pubkey0Inv``, ``pubkey1Inv``,             no
        ``privkey0Inv``-``privkey3Inv``
26      ``dmcDis``, ``dmcInv``                      DMC
27      ``xspisramEn``, ``xspisramInv``             xSPI
28      ``wdtDis``, ``wdtResetEn``                  watchdog
29-30   ``altMstrBootEn``, ``altMstrBootDis``,      boot mode
        ``altSlaveBootEn``, ``altSlaveBootDis``
31      ``benchmark_En`` (low half-word)            boot mode
31      ``fastcguDis`` (high half-word)             clocks
32      ``dmcDecDis`` (low half-word)               DMC
32      ``secBootHSMDis`` (high half-word)          boot mode
33      ``otpTiming``                               never written
======  ==========================================  ====================

=======================  =================================================
Flag                     Settings
=======================  =================================================
``BOOT_MODE_UNCHECKED``  ``bootModeDisable`` (bit *n* - 1 disables
                         ``SYS_BMODE`` *n*), the flash start addresses,
                         the boot commands, the alternate boot bits,
                         ``benchmark_En`` and ``secBootHSMDis``
``CGU_UNCHECKED``        the ``cgu0``, ``cgu1`` and ``cdu`` settings and
                         ``fastcguDis``
``DMC_UNCHECKED``        ``dmcDis``, ``dmcInv`` and ``dmcDecDis``
``XSPI_UNCHECKED``       ``xspi_phy_cfg``, ``xspi1_phy_cfg``,
                         ``xspi_sram_phytrain_cfg``, ``xspi_sram_config``,
                         ``xspisramEn`` and ``xspisramInv``
``WDT_UNCHECKED``        ``watchdog_count``, ``wdtDis`` and ``wdtResetEn``
=======================  =================================================

``bootModeDisable`` bit *n* - 1 disables ``SYS_BMODE`` *n*.

======  =======================  ===========================================
Bit     Name                     Meaning
======  =======================  ===========================================
16-17                            reserved, 0
18      ``EMU_KEY_BLANK``        lock with a blank debug key, i.e. the
                                 all-zero debug key
19      ``BOOT_MODE_UNCHECKED``  program boot mode settings
20      ``CGU_UNCHECKED``        program clock settings
21      ``DMC_UNCHECKED``        program DMC settings
22      ``PUBLIC_KEY_BLANK``     lock without a public key, for HSM-assisted
                                 secure boot
23      ``XSPI_UNCHECKED``       program xSPI settings
24      ``WDT_UNCHECKED``        program watchdog settings
======  =======================  ===========================================

A flag that several families share has the same bit number in each of them.

The silicon anomaly list contains no OTP anomalies. Secure boot uses
ECDSA-224 or ECDSA-256 keys, as the data sheet states ("Cryptographic
Hardware Accelerators").

Tool
----

``tools/adsp_otp_buf.py`` (Python 3, no dependencies) builds buffers from a
JSON description and decodes them::

    tools/adsp_otp_buf.py build SPEC.json -o BUF.bin [--dry-run]
                               [--library-dir DIR | --library FILE]
    tools/adsp_otp_buf.py show FILE
    tools/adsp_otp_buf.py fields [--soc sc58x|sc594|sc598|sc84x]

Example description::

    {
      "soc": "sc58x",
      "flags": ["lock", "fsn-copy"],
      "fields": {
        "public_key0": { "file": "pubkey.bin" },
        "pvt_128key0": { "file": "enckey.bin" },
        "secure_emu_key": [0, 17, 34, 51, 68, 85, 102, 119,
                           136, 153, 170, 187, 204, 221, 238, 255],
        "gp1": { "offset": 14, "data": ["0xbe", "0xef"] },
        "boot_info": { "bcfg": { "pubkey1Inv": 1 } },
        "bootModeDisable": ["uart"],
        "antiroll_nv_cntr": 1
      }
    }

Data is always an array of bytes in OTP address order, lowest address
first; each byte is an integer (0-255) or a ``"0x.."`` string. There is no
other form, so there is no byte order to get wrong. The example programs
``gp1`` bytes 14 and 15 (OTP 0x30e, 0x30f) with 0xbe and 0xef, so a byte
dump such as Linux's ``hexdump -C`` of the NVMEM device shows ``be ef`` at
0x30e. ``fuse read 0 0xc3`` shows the 32-bit word holding them, which reads
little-endian: ``efbe0000``. Data must start at, and
be a whole number of, the SoC's write units (2 bytes on every SoC so far).

* ``soc``: ``sc58x`` (or ``sc584``, ``sc589``); ``sc594`` and ``sc598``,
  the two ADSP-SC59x families; ``sc84x`` (or ``sc846``).
* ``flags``: ``lock`` and ``dry-run``, and the SoC's. ADSP-SC58x:
  ``fsn-copy``, ``fsn-ignore``, ``emu-key-blank``, ``boot-mode-unchecked``,
  ``cgu-unchecked``, ``dmc-unchecked``. ADSP-SC59x: ``emu-key-blank``,
  ``public-key-blank``, ``boot-mode-unchecked``, ``cgu-unchecked``,
  ``dmc-unchecked`` and, for ``sc594``, ``autodetect-unchecked``.
  ADSP-SC84x: ``emu-key-blank``, ``public-key-blank``,
  ``boot-mode-unchecked``, ``cgu-unchecked``, ``dmc-unchecked``,
  ``xspi-unchecked``, ``wdt-unchecked``.
* Field values: an array of bytes, written from the start of the field
  (possibly shorter than it); ``{"offset": N, "data": [bytes]}`` for bytes
  at byte offset N within the field; or ``{"file": "path"}`` (optionally
  with ``"offset"``) for the bytes of a binary file, in file order, the path
  being relative to the description. Key fields take adi_signtool's files
  directly, see `Keys from adi_signtool`_.
* Values rather than data, given as integers, which the tool turns into
  bytes:

  * ``boot_info``: also an object of named sub-fields in groups: ``cgu``,
    ``bcmd``, ``bcfg`` and ``val14`` on the ADSP-SC58x
    (``ADI_ROM_OTP_BOOT_INFO``); ``cgu``, ``flash``, ``bcmd``, ``rdcr`` and
    ``bcfg`` on the ADSP-SC59x; ``cgu0``, ``cgu1``, ``cdu``, ``flash``,
    ``bcmd`` and ``bcfg`` on the ADSP-SC84x; see ``fields`` for the names;
  * ``bootModeDisable``: an integer or a list of boot modes. ADSP-SC58x:
    ``spi-master``, ``spi-slave``, ``linkport``, ``uart``. ADSP-SC59x, in
    ``SYS_BMODE`` order: ``spi-master``, ``spi-slave``, ``uart``,
    ``linkport``, ``ospi-master`` and, for ``sc598``, ``emmc``. ADSP-SC84x,
    in ``SYS_BMODE`` order: ``spi-flash``, ``spi-host``, ``uart``,
    ``ext-linkport``, ``xspi0``, ``emmc``, ``xspi1``, ``linkport``;
  * ``emu_key_disable`` (ADSP-SC59x, ADSP-SC84x): also an object,
    ``{"emu_key0_disable": 1}``;
  * ``antiroll_nv_cntr``: the target count.

* ``raw``: an array of ``{"offset": N, "data": [bytes]}`` or
  ``{"offset": N, "file": "path"}`` at absolute OTP offsets.

The tool checks the layout, the write units and the guarded bytes; U-Boot
checks everything against the part, so run the ``--dry-run`` buffer first.

For the ADSP-SC59x and the ADSP-SC84x, ``build`` adds the OTP library of the
SoC family to the buffer (see `The OTP library`_). The description does not
mention the library. The tool reads the file
``adsp-uboot-otp-lib-<family>.bin`` from the directory that is given with
``--library-dir DIR`` or, without this option, in the ``ADSP_OTP_LIB_DIR``
environment variable. Alternatively, ``--library FILE`` names the library
file itself. ``build`` fails if none of them is given::

    $ export ADSP_OTP_LIB_DIR=/path/to/otp-libraries
    $ tools/adsp_otp_buf.py build provision.json -o provision.bin

The tool checks that the file is a library for the SoC family. ``build`` and
``show`` print the version of the library, its build information and its
SHA-256. ``show`` also accepts a library file instead of a buffer.

Keys from adi_signtool
~~~~~~~~~~~~~~~~~~~~~~

The key fields take the files that adi_signtool (CCES) produces or uses, as
they are; their bytes go into the OTP unchanged. The boot ROM of the
ADSP-SC58x reads both kinds of key in the order adi_signtool writes them.
For the families that are programmed through an OTP library, the same
order is assumed: neither the manuals nor the OTP service state how their
boot ROMs read a key from the OTP. The fields take these files:

=========================  ==================================================
Field                      File
=========================  ==================================================
``public_key0``,           the public key for authentication (BLp, BLx, BLw):
``public_key1``            ``adi_signtool getkey -type BLKey -key
                           keychain.der -outfile pubkey.bin`` (56 bytes, or
                           64 for ECDSA-256), or the C header of ``-type
                           BLKeyC``
``pvt_128key0``-``3``      an AES-128 key file (16 bytes): the ``-enckey``
                           file for BLx, the ``-wrapkey`` file for BLw
=========================  ==================================================

* The public key is the ECDSA-224 point Qx then Qy, 28 bytes each, most
  significant byte first. The ROM copies the 56 bytes it reads from the
  field into its key structure and loads each coordinate most significant
  byte first, so the field holds the file's bytes from its start, the last 8
  bytes blank. The same bytes result from programming the ``BLKeyC`` array
  with ``adi_rom_otp_pgm()``, which programs memory as it is. The tool checks
  that the key is a point on the secp224r1 curve, which a reordered,
  truncated or wrong file is not, and refuses DER keypairs (they hold the
  private key) and, for the ADSP-SC58x, ECDSA-256 keys.
* The ADSP-SC59x takes ECDSA-224 and ECDSA-256 keys, in the same layouts
  as the ADSP-SC84x. The tool checks the point against the curve that the
  size of the key gives.
* The ADSP-SC84x takes ECDSA-224 and ECDSA-256 keys (``adi_signtool
  genkeypair -algo ecdsa224`` or ``-algo ecdsa256``). An ECDSA-256 key, Qx
  then Qy, 32 bytes each, fills the field; an ECDSA-224 key is programmed
  as on the ADSP-SC58x, the last 8 bytes blank. The tool checks the point
  against the curve that the size of the key gives.
* The boot ROM of the ADSP-SC58x copies an AES key's 16 bytes from the
  field into the AES engine's key record as they are, as it does with the
  stream's IV, so the field holds the key file's bytes.
* Secure boot uses the first key not invalidated in ``boot_info`` (see
  `Locking`_): program the key into that field, and verify secure boot with a
  stream signed (and encrypted) with it before locking.

``secure_emu_key`` also takes the debug key as a debugger presents it::

    "secure_emu_key": { "userkey": ["0x12345678", "0x9abcdef0",
                                    "0x00000000", "0x5f5f5f5f"] }

``USERKEY0`` first; each value goes to 0x1c8 + 4 *n* little-endian (here
``78 56 34 12 f0 de bc 9a 00 00 00 00 5f 5f 5f 5f``), which the ROM loads into
``TAPC_SDBGKEYn``; for the families that are programmed through an OTP
library, this is assumed. The tool refuses an all-zero key and prints the
matching OpenOCD arguments
(``-c "set USERKEY0_Proc0 0x12345678; ..."``); keep them
secret. The ADSP-SC59x and the ADSP-SC84x have two keys,
``secure_emu_key0`` and ``secure_emu_key1``. Each is given in the same way,
as four values on the ADSP-SC59x and as eight values (``USERKEY0``-``7``)
on the ADSP-SC84x. If ``emu_key_disable`` in the same description disables
``secure_emu_key0``, the boot ROM loads ``secure_emu_key1`` instead, and the
tool prints the OpenOCD arguments only for that key, or for none if both
keys are disabled or both are all ones.

Driver structure and adding a SoC family
----------------------------------------

``drivers/misc/adsp-otp.h`` is the interface between the two parts of the
driver:

* ``adsp-otp.c`` is the U-Boot driver and knows no SoC. Its compatible table
  maps each compatible to a SoC family's ``struct adsp_otp_soc``. It parses
  requests, applies the rules above that every OTP shares from the SoC's
  data (fields, write size, guarded bytes), and owns the sequence: check,
  report, apply, verify the whole OTP area, lock.
* ``adsp-otp-<soc>.c`` is everything about one SoC family: its data (buffer
  SoC id and flags, write size, field table, guarded bytes) and its
  operations (``struct adsp_otp_soc_ops``): ``read()``, ``read_counter()``
  and ``lock_state()``; ``prepare()``, which may add data to a request
  before it is checked (e.g. the FSN copy); ``check()``, its own rules,
  which can only refuse more than the generic ones; ``apply()``, which
  programs a checked request in whatever order and with whatever
  precautions the SoC needs; and ``lock()``, which ``adsp-otp.c`` only calls
  once everything has been verified.
* ``adsp-otp-fuse.c`` maps the ``fuse`` commands to the driver.

The ADSP-SC58x code calls its boot ROM through ``include/adsp_rom.h``. The
ADSP-SC59x and the ADSP-SC84x work in the same way and share their code.
``adsp-otp-otpc.c`` loads the OTP library from a buffer, programs the OTP
through it, and implements the rules that these families share. Each family
is described by a ``struct adsp_otpc_soc`` (``adsp-otp-otpc.h``).
``adsp-otp-sc59x.c`` and ``adsp-otp-sc84x.c`` contain this data, and the one
rule that only applies to the ADSP-SC594 family.

On sandbox, ``adsp-otp-sc58x-sandbox.c`` emulates the boot ROM of the
ADSP-SC58x at the level of its registers, and ``adsp-otpc-sandbox.c``
emulates the other parts and an OTP library for them. The unit tests in
``test/dm/adsp_otp.c`` and ``test/dm/adsp_otp_otpc.c`` (``ut dm adsp_otp*``)
therefore run the real sequences of the driver and the real rules of each
family, including failures of the ROM, of the controller and of the library,
and the anomaly workarounds. The emulated library is not a real one: how
these parts are programmed is covered by the tests of the real libraries.

To add a SoC family, add an ``adsp-otp-<soc>.c`` file with its data, its
compatibles in ``adsp-otp.c``, and a ``CONFIG_ADSP_OTP_<SOC>`` option. The
data starts with the ``struct adsp_otp_soc`` of the family, which is the only
part that ``adsp-otp.c`` uses, followed by the data that the SoC code
requires. For example, ``struct adi_sc58x_soc`` adds the boot ROM API of the
ADSP-SC58x, and ``struct adsp_otpc_soc`` adds the data for the rules of its
families. The ADSP-SC59x and the ADSP-SC84x were added in this way, without
changes to the rules or to the sequence in ``adsp-otp.c``. A family that is
programmed through an OTP library only requires its ``struct adsp_otpc_soc``
and its library.
