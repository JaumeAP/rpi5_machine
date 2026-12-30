# Linux image for a Raspberry Pi 5

A small Linux for a Raspberry Pi 5, the machine's or a real one, built with Buildroot 2026.11 and compiled for its
Cortex-A76, to put an application in. `scripts/rpi5-image` builds it, and an application brings only what is its own.

- The Raspberry Pi kernel 6.12, with its drivers built in and no modules (`linux.config`).
- Bootlin's GCC and glibc for aarch64, which Buildroot downloads.
- The system on the card is read-only and what changes is in memory, so the power can be cut at any moment.
- A login on the serial console: `root`, with no password. Set one before the board goes on a network.

```sh
scripts/rpi5-image build ../image                  # the image alone
scripts/rpi5-image build ../image-app path/to/app  # with an application
make check-image IMAGE=../image/buildroot/images/sdcard.img
```

It builds on Linux, and takes Buildroot's build requirements, about 15 GB of disk and the network. As root, set
`FORCE_UNSAFE_CONFIGURE=1`.

## An application

A directory that is a [Buildroot external tree](https://buildroot.org/downloads/manual/manual.html#outside-br-custom):
`external.desc`, `external.mk`, `Config.in` and its packages, and besides them `app.config`, with lines of a Buildroot
configuration. They are added to `base.config` and win over it. So an application can have its own `config.txt`,
`cmdline.txt`, host name or kernel options (`BR2_LINUX_KERNEL_CONFIG_FRAGMENT_FILES`), and more files:

```
BR2_PACKAGE_MY_APP=y
BR2_ROOTFS_OVERLAY="$(BR2_EXTERNAL_RPI5_IMAGE_PATH)/overlay $(BR2_EXTERNAL_MY_APP_PATH)/overlay"
```

Buildroot does not see everything that a change of configuration asks for. After one, build in a new `OUT/buildroot`;
`OUT/downloads` and `OUT/ccache` keep that short.

## The saved build

The release `image-cache` of this repository holds the compiler, the other downloads and the objects of the image
without an application. `rpi5-image build` takes them when `OUT` is new, and compiles everything if there are none. The
workflow *Image*, run by hand on GitHub, makes them again; run it after a change in this directory. `rpi5-image pack`
refuses an `OUT` that has built an application, whose objects would be published.

The saved build is used only if its SHA-256 is the one in `image/cache.sha256`: commit there the line that the workflow
prints in its summary. Without that file, or with another sum, everything is compiled.

## Updating

The Buildroot submodule, the kernel commit in `base.config` and the patches and script that `base.config` takes from
Buildroot's `board/` move together; `BR2_DOWNLOAD_FORCE_CHECK_HASHES` asks for the hash of the new kernel tarball. To
save a changed kernel configuration to `linux.config`, run `make -C OUT/buildroot linux-update-defconfig`.
