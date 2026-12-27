# SPDX-License-Identifier: GPL-2.0-or-later
#
# The device configuration of 'make fuzz': the raspi5b machine and the
# devices that its fuzzing targets plug into its buses.

include raspi5b-only.mak

CONFIG_AT24C=y
CONFIG_NVME_PCI=y
CONFIG_SSI_M25P80=y
CONFIG_USB_HID=y
CONFIG_USB_STORAGE_CLASSIC=y
