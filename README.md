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

    git clone -b nabz https://github.com/herve-checkfirst/st25r391x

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

Driver creates device /dev/nfc0 (class `st25r391x`, in /sys/class/st25r391x).

The interface was developed with companion Python library
[pynfcdev](https://github.com/pguyot/pynfcdev).

Messages travel both ways as a 3-byte header (type, then payload length,
16 bits little endian) followed by the payload; `nfc.h` lists them. Only one
client may open the device at a time: a second open() fails with EBUSY.
The device is a stream: pread(), pwrite() and lseek() fail with ESPIPE.

read() waits for the first byte, then returns what the driver queued, up to
the length asked: a message may come in several calls, and one call may
return several messages. Messages are queued whole: when the client does not
read and the 8 KiB buffer is full, the driver drops the next messages (and
logs it).

write() takes the bytes of one message at most per call, and may return less
than it was given: write the rest again. It fails with:

- EMSGSIZE when the header announces a payload longer than 1282 bytes
  (1285 bytes with the header): the header is dropped and the next byte
  written is read as a new header.

While a transceive request is pending, write() waits, and poll() does not
report POLLOUT.

The ioctl NFC_RD_GET_PROTOCOL_VERSION (`nfc.h`) writes the version of the
protocol, a 64-bit value, NFC_PROTOCOL_VERSION_1.

Errors common to the calls:

- ENODEV once the reader is gone (driver unbound): read(), write() and
  ioctl() fail with it, poll() reports POLLHUP and POLLERR; close the device;
- EINTR when a signal interrupts a wait (the call is restarted instead if
  the handler was installed with SA_RESTART);
- EFAULT on a bad buffer address; read() and write() return the count of
  the bytes already copied, if any, rather than fail;
- EAGAIN with O_NONBLOCK, rather than wait: read() when no byte is waiting
  (or another reader of the same file waits), write() while a polling cycle
  runs or a transceive request is pending. write() may thus fail with EAGAIN
  although poll() reported POLLOUT: retry after a few milliseconds.
