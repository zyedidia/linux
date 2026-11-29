# SPDX-License-Identifier: GPL-2.0
obj-$(CONFIG_VDUSE_GUEST) += vduse_guest.o
vduse_guest-y := core.o
vduse_guest-$(CONFIG_VDUSE_GUEST_BLK) += blk.o
vduse_guest-$(CONFIG_VDUSE_GUEST_WLAN) += wlan.o
vduse_guest-$(CONFIG_VDUSE_GUEST_NET) += net.o
vduse_guest-$(CONFIG_VDUSE_GUEST_GPU) += gpu.o amdgpu.o gpu_display.o
vduse_guest-$(CONFIG_VDUSE_GUEST_INPUT) += input.o
vduse_guest-$(CONFIG_VDUSE_GUEST_STORAGE) += storage.o fs.o
vduse_guest-$(CONFIG_VDUSE_GUEST_PCI) += pci.o
