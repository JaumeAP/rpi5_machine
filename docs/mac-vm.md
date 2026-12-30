# Màquina virtual Linux ARM64 en un Mac Apple Silicon (M5, més de 64 GB)

El codi ARM64 corre natiu. És una màquina genèrica, no una Raspberry Pi 5:
no hi ha `RP1` ni GPIO. Per a la placa cal l'emulador `raspi5b` d'aquest
repo (no provat a macOS).

## Passos amb UTM

1. Baixa UTM: <https://mac.getutm.app>
2. Baixa la ISO d'Ubuntu Server ARM64: <https://ubuntu.com/download/server/arm>
3. UTM: «Create a New Virtual Machine», «Virtualize», «Linux».
4. Tria la ISO, 8 GB de RAM (o més) i 4-8 nuclis.
5. Arrenca i instal·la Ubuntu.

No triïs «Emulate»: seria lent.

## Alternativa per terminal

Cal un kernel ARM64 genèric (`Image`) i un `rootfs.cpio.gz`.

    brew install qemu
    qemu-system-aarch64 -M virt -accel hvf -cpu host -smp 4 -m 4G -nographic \
        -kernel Image -initrd rootfs.cpio.gz -append console=ttyAMA0
