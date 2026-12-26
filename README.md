# Meluis OS 17

OS hobi 64-bit sederhana dengan UI grafis (framebuffer) yang bisa dijalankan di **QEMU** atau **VirtualBox**.

## Fitur
- Boot 64-bit lewat **Limine** (BIOS & UEFI)
- Mode grafis **framebuffer** resolusi tinggi (bukan VGA teks/pixel chunk)
- UI berwarna double-buffered: gradient background, taskbar, start menu, ikon desktop, kursor mouse
- **Phone mode (default)**: shell HP ala PixelOS — frame HP, status bar (jam RTC, sinyal, Wi-Fi, baterai), home screen + widget jam/search, app drawer, recents, nav bar (back/home/recent), lock screen HP. Balik ke desktop dari Settings → Phone mode.
- Window bisa digeser, di-close, di-minimize, di-maximize (animasi buka/slide halus)
- Aplikasi: Welcome, Settings (tema wallpaper, dark mode, animasi, ikon, ganti password, lock), Notes (Simpan ke Files), Calculator, About, Files (explorer virtual), Terminal/CMD (`help`, `ls`, `open`, `wallpaper`, `lock`, dll)
- Lock screen dengan jam besar + password (default `1234`, bisa diganti di Settings)
- Input keyboard (PS/2) + mouse (PS/2, klik/drag)

## Struktur
- `src/main.c`      — kernel + UI + input
- `src/isr.S`       — interrupt stub
- `src/font.h`      — bitmap font 8x16
- `src/limine.h`    — header protokol Limine
- `linker.ld`       — linker script
- `limine.conf`     — konfigurasi boot Limine
- `Makefile`        — build & run

## Cara Build (Linux / WSL Ubuntu)

Install dependensi:
```bash
sudo apt update
sudo apt install -y build-essential git xorriso mtools qemu-system-x86
# Jika punya cross-compiler:
# sudo apt install -y gcc-x86-64-linux-gnu
```

Jika tidak punya `x86_64-elf-gcc`, kamu bisa pakai toolchain sistem dengan override (untuk build sederhana) atau pasang cross-compiler. Contoh dengan clang:
```bash
sudo apt install -y clang lld
make CC=clang LD=ld.lld AS=clang
```

Build ISO:
```bash
make iso
```

Perintah ini akan mengunduh Limine (branch `v8.x-binary`) otomatis saat pertama kali build.

## Jalankan di QEMU
```bash
make run
```
atau manual:
```bash
qemu-system-x86_64 -M q35 -m 512M -cdrom meluis-os17.iso
```

## Jalankan di VirtualBox
1. Buat VM baru: Type **Other**, Version **Other/Unknown (64-bit)**.
2. RAM minimal 512 MB (buat back-buffer UI).
3. Jangan perlu hard disk.
4. Di **Settings > Storage**, attach `meluis-os17.iso` ke optical drive.
5. Di **Settings > System**, aktifkan **EFI** (opsional, bisa juga BIOS) dan pastikan I/O APIC aktif.
6. Di **Settings > Display**, beri Video Memory 32 MB+.
7. Start VM.

> Catatan: mouse memakai PS/2. Di VirtualBox, setting pointing device "PS/2 Mouse" paling kompatibel.

## Catatan
Ini adalah OS hobi/edukasi (bukan OS produksi). Tujuannya menunjukkan boot 64-bit, framebuffer UI berwarna, dan input dasar.
