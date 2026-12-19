# ST25R3916/7 driver for Linux (Raspbian)

[![GitHub Super-Linter](https://github.com/pguyot/st25r391x/actions/workflows/super-linter.yml/badge.svg)](https://github.com/marketplace/actions/super-linter)
[![ARM Runner](https://github.com/pguyot/st25r391x/actions/workflows/arm-runner.yml/badge.svg)](https://github.com/marketplace/actions/arm-runner)
[![Codacy](https://app.codacy.com/project/badge/Grade/96d2668f5ebb4213b6dce54ba43be63f)](https://www.codacy.com/gh/pguyot/st25r391x/dashboard)

## Datasheet and technical documents

- [Official documentation](https://www.st.com/en/nfc/st25r3916.html) from ST
- ISO-14443-2 specification
- ISO-14443-3 specification
- ISO-14443-4 specification
- NFC Type 2 Tags specification
- NXP AN10833 for tag identification (to identify MIFARE classic tags)
- [SRI512](https://www.advanide.de/wp-content/uploads/products/rfid/SRI512.pdf)
for ST25TB protocol

## Electronic interface

This driver is designed for an ST25R3916 or ST25R3917 only connected on I2C bus
(with no interrupt line). It was developed specifically for
([Nabaztag 2022 NFC card](https://tagtagtag.fr/)

It can also be used with ST Microelectronics evaluation board after a small
configuration (a soldering iron is required).

## Installation

Install requirements

    sudo apt-get install raspberrypi-kernel-headers

Clone source code.

    git clone https://github.com/pguyot/st25r391x

Compile and install with

    cd st25r391x
    make
    sudo make install

Makefile will automatically edit /boot/config.txt (/boot/firmware/config.txt on
Bookworm and later) and add/enable if required
the following params and overlays:

    dtparam=i2c_arm=on
    dtoverlay=st25r391x

You might want to review changes before rebooting.

Reboot.

## Interface

Driver creates device /dev/nfc0

The interface was developed with companion Python library
[pynfcdev](https://github.com/pguyot/pynfcdev).

Messages travel both ways as a 3-byte header (type, then payload length,
16 bits little endian) followed by the payload; `nfc.h` lists them. Only one
client may open the device at a time: a second open() fails with EBUSY.

write() takes the bytes of one message at most per call, and may return less
than it was given: write the rest again. It fails with:

- EMSGSIZE when the header announces a payload longer than 1282 bytes
  (1285 bytes with the header): the header is dropped and the next byte
  written is read as a new header;
- ENODEV once the reader is gone (driver unbound); read() fails with ENODEV
  too, and poll() reports POLLHUP and POLLERR.

While a transceive request is pending, write() waits, and poll() does not
report POLLOUT.
