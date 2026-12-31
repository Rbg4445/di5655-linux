# DI5655 (ESS ES2898) sürücü iskeleti

    driver/        Linux modülü (6.6+) ve ortak register tanımları
    qemu-device/   QEMU 11.2 sanal PCI kartı
    scripts/       QEMU derleme, uçtan uca test, telefon santrali
    .github/       aynı testleri GitHub'ın Ubuntu makinesinde çalıştırır
    docs/          donanım kanıtları ve varsayımlar

`/dev/ttyDI5655` AT komutlarını anlayan bir modem gibi davranır, ancak hat
sanaldır: ses modülasyonu (DSP data pump) yoktur.
Gerçek kartta `probe()` donanıma dokunmadan `-ENODEV` döner.

## AT komutları

| Komut | İşlev |
|---|---|
| `ATD...` / `ATA` | ara / gelen aramayı cevapla |
| `+++`, `ATO`, `ATH` | komut kipine geç, veriye dön, kapat |
| `ATE` `ATV` `ATQ` | yankı, metin/sayı sonuç, sessiz |
| `ATSn=v`, `ATSn?` | S0-S12; etkili olanlar S0, S2-S5, S7, S12 |
| `ATI`, `AT+GMI`, `AT+GMM`, `AT+FCLASS?` | kimlik, sınıf (yalnızca veri: 0) |
| `ATZ`, `AT&F` | ayarları sıfırla (`ATZ` aramayı da kapatır) |
| `AT&C0/1`, `AT&D0/2` | DCD ve DTR davranışı |
| `ATL` `ATM` `ATX` `AT&K` | kabul edilir, etkisi yok |

Port kapanınca veya DTR düşünce arama biter.

## Ubuntu

    sudo apt install build-essential linux-headers-$(uname -r) busybox-static \
        cpio git ninja-build pkg-config python3-venv libglib2.0-dev flex bison
    make -C driver
    scripts/build-qemu.sh /yol/qemu-11.2.0
    sudo install -m 644 /boot/vmlinuz-$(uname -r) /tmp/vmlinuz
    QEMU=/yol/qemu-11.2.0/build/qemu-system-x86_64 KERNEL=/tmp/vmlinuz scripts/run-test.sh

## Hattın diğer ucu

**Santral** (numaralı arama, `BUSY`, `NO DIALTONE`): `scripts/exchange.py`

    scripts/exchange.py --modem 101=/tmp/101.sock --modem 102=/tmp/102.sock --phone 200

Her sanal makineye kendi hattı verilir:

    -chardev socket,id=hat,path=/tmp/101.sock,reconnect-ms=500 -device di5655,chardev=hat,exchange=on

101'deki makine `ATD102` ile diğerini arar. 200 simüle bir telefondur ve
santralin penceresinden kullanılır: `200 call 101`, `200 answer`, `200 hangup`.
Telefonda modem olmadığı için bu aramalar `CONNECT` vermez; ses de taşınmaz.

**Tek soket:** `exchange=on` olmadan sokete bağlanmak telefonu çaldırır, veri
olduğu gibi taşınır. **chardev yoksa** her arama loopback'e bağlanır.

## pppd

Cevaplayan makinede porta `ATS0=1` yazıp `CONNECT` beklendikten sonra
`pppd /dev/ttyDI5655 10.0.0.1:10.0.0.2 noauth modem`; arayan makinede:

    pppd /dev/ttyDI5655 noauth nodetach modem crtscts \
        connect "chat '' ATZ OK ATDT102 CONNECT ''"

`scripts/guest-init.sh` içindeki `isp` ve `friend` senaryoları tam örnektir.
