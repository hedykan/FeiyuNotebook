#!/usr/bin/env python3
"""The board package's SD library, copied into build/ with the end of its writes put right (D72).

A write of several blocks ends with a stop token, and the card says it is busy one byte later. The library asks
for the card's status without that byte: now and then it takes the first busy byte for the answer and the 0xFF
after it for every error at once. The blocks are on the card, the write fails (errno 5), and the card is set aside.
Corrected in arduino-esp32 3.3.13 (their #12970, #12979): from then on the library is copied as it is.

usage: sd_lib.py <the package's folder> <where to>
"""
import pathlib
import shutil
import sys

WAS = """void sdStop(uint8_t pdrv) {
  s_cards[pdrv]->spi->write(0xFD);
}
"""
NOW = """void sdStop(uint8_t pdrv) {
  s_cards[pdrv]->spi->write(0xFD);
  s_cards[pdrv]->spi->transfer(0xFF);  // the card is busy from the next byte on
  sdWait(pdrv, 500);
}
"""

if len(sys.argv) != 3:
    sys.exit(__doc__)
src, dst = pathlib.Path(sys.argv[1]) / "libraries" / "SD", pathlib.Path(sys.argv[2])
if not (src / "src" / "sd_diskio.cpp").is_file():
    sys.exit(f"sd_lib.py: no SD library in {src}")
text = (src / "src" / "sd_diskio.cpp").read_text()
if "SD_TOKEN_STOP_TRAN" not in text:
    if text.count(WAS) != 1:
        sys.exit("sd_lib.py: sdStop() is not the one it knows: look at it again")
    text = text.replace(WAS, NOW)
out = dst / "src" / "sd_diskio.cpp"
if not (out.is_file() and out.read_text() == text):   # the same: left alone, so that nothing is compiled again
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(src, dst, ignore=shutil.ignore_patterns("examples"))
    out.write_text(text)
