#!/usr/bin/env python3
"""Create a build-local diskio.c with CMD18 start and CMD12 stop helpers.

The helper lives in the same translation unit as diskio.c so it can use the
kernel's private CardType and therefore handles SDHC block addressing and older
byte-addressed SDSC cards correctly.
"""
import sys
from pathlib import Path
if len(sys.argv)!=3: raise SystemExit('usage: prepare_diskio_stream.py <kernel-diskio.c> <out.c>')
src=Path(sys.argv[1]).read_text()
if 'CardType' not in src or 'send_cmd' not in src:
    raise SystemExit('kernel diskio.c is not the expected Uzebox implementation')
append=r'''

/* UzeBadApple build-local direct-stream extension.  Begin a true multi-block read
 * and leave CS asserted.  The first 0xfe token is consumed here, so the next
 * SPI exchange returns file byte 0 of the selected LBA. */
BYTE uzv_sd_stream_start (DWORD lba)
{
    WORD timeout = 40000;
    BYTE rc;
    if (!(CardType & CT_BLOCK)) lba *= 512UL;
    if (send_cmd((BYTE)(0x40u + 18u), lba) != 0u) return 1u;
    do {
        rc = rcv_spi();
    } while (rc == 0xffu && --timeout);
    return rc == 0xfeu ? 0u : 2u;
}

/* Stop the active CMD18 after foreground has drained the current data block
 * and its two CRC bytes. CMD12 has a mandatory one-byte SPI ``stuff`` response
 * before R1, so do not use this old Petit FatFs send_cmd() helper directly: it
 * does not have the standard CMD12 special case. Build the command explicitly,
 * discard the stuff byte, then wait for both R1 and the following R1b busy time. */
BYTE uzv_sd_stream_stop (void)
{
    WORD timeout = 40000;
    BYTE n = 10, rc;

    DESELECT();
    (void)rcv_spi();
    SELECT();
    (void)rcv_spi();
    xmit_spi((BYTE)(0x40u + 12u));
    xmit_spi(0u); xmit_spi(0u); xmit_spi(0u); xmit_spi(0u);
    xmit_spi(0x01u);

    (void)rcv_spi();                 /* CMD12 SPI stuff byte */
    do {
        rc = rcv_spi();
    } while ((rc & 0x80u) && --n);
    if ((rc & 0x80u) || rc > 1u) {
        DESELECT();
        (void)rcv_spi();
        return 1u;
    }

    while (rcv_spi() != 0xffu && --timeout) {}
    DESELECT();
    (void)rcv_spi();
    return timeout ? 0u : 2u;
}
'''
Path(sys.argv[2]).parent.mkdir(parents=True,exist_ok=True)
Path(sys.argv[2]).write_text(src+append)
