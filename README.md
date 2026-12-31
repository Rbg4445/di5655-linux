# DI5655 (ESS ES2898) sürücü iskeleti

[![test](https://github.com/Rbg4445/di5655-linux/actions/workflows/test.yml/badge.svg)](https://github.com/Rbg4445/di5655-linux/actions/workflows/test.yml)
[![sürüm](https://img.shields.io/github/v/release/Rbg4445/di5655-linux?label=s%C3%BCr%C3%BCm)](https://github.com/Rbg4445/di5655-linux/releases)
[![lisans](https://img.shields.io/badge/lisans-GPL--2.0--or--later-blue)](LICENSE)

Creative Modem Blaster PCI DI5655 için Linux sürücüsü ve gerçek kart olmadan
denemek için QEMU sanal kartı ile telefon santrali. **Gerçek kartla henüz
çalışmaz.**

    driver/        Linux modülü (6.6+) ve ortak register tanımları
    qemu-device/   QEMU 11.2 sanal PCI kartı
    scripts/       QEMU derleme, uçtan uca test, telefon santrali
    .github/       aynı testleri GitHub'ın Ubuntu makinesinde çalıştırır
    docs/          donanım kanıtları ve varsayımlar

`/dev/ttyDI5655` AT komutlarını anlayan bir modem gibi davranır, ancak hat
sanaldır: ses modülasyonu (DSP data pump) yoktur.
Gerçek kartta `probe()` kartı kullanmadan bırakır; denemek için aşağıdaki
"Gerçek kart" bölümüne bakın.

## İstatistikler

| Ölçüm | Değer |
|---|---|
| Test senaryosu | 8, her biri Ubuntu 24.04'ün iki çekirdeğinde (GA ve HWE) |
| Geç kalan okuyucuya bozulmadan taşınan veri | 3 MB |
| PPP üstünden bozulmadan taşınan veri | arama başına her yönde 300 KB, 2 arama |
| Üst üste modül yükleme / kaldırma | 20 |
| Sürücü | 1308 satır C |
| QEMU sanal kartı | 542 satır C |

Her sürümün test sonucu ve ping süreleri
[sürüm sayfasında](https://github.com/Rbg4445/di5655-linux/releases) yazar. Sanal
hat ses modülasyonu yapmadığı için bunlar gerçek bir modemin hızını göstermez.

## Gerçek kart

Sürücü gerçek kartla **arama yapamaz**. Eksik olanlar: karta yüklenen DSP
yazılımı (telif altında, depoda yok), onunla konuşma biçimi ve V.90 ses
modülasyonu. Şimdilik kartı yalnızca sınayabilir:

    sudo modprobe -r di5655
    sudo modprobe di5655 test_real=1    # "No such device" beklenen sonuçtur
    sudo dmesg | grep di5655
    lspci -nnvv -d 125d:2898

`test_real=1` kartın DSP'sini resetler, geçici belleğine birkaç sözcük yazıp
geri okur ve kartın kaynaklarını yazdırır. Gerçek bir kartta denenmedi; başka
sürücü kartı kullanırken çalıştırmayın. Çıktıyı
[issue](https://github.com/Rbg4445/di5655-linux/issues) olarak göndermek,
[varsayımları](docs/hardware.md) doğrulamaya yarar.

## Güvenlik

- Kod güvenlik denetiminden geçmedi; test makinesinde kullanın.
- Aşağıdaki `pppd` örneği `noauth` kullanır: arayan herkes bağlanır. Simülasyon
  dışında CHAP parolası kullanın.
- `exchange.py` kimlik doğrulamaz; soketlerini paylaşılan bir makinede `/tmp`
  altına koymayın.
- Kaynaktan derlenen modül imzasızdır. Secure Boot açıksa imzalanması ve
  anahtarın (MOK) sisteme tanıtılması gerekir.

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

## Ubuntu'ya kurulum

Paketi [sürümler sayfasından](https://github.com/Rbg4445/di5655-linux/releases/latest)
indirip kurun (Ubuntu 24.04, çekirdek 6.6 veya üstü):

    sudo apt install linux-headers-$(uname -r) ./di5655-dkms_0.1.1_all.deb

DKMS modülü çekirdeğe göre derler ve çekirdek güncellenince yeniden derler.
Modem olarak yalnızca QEMU sanal kartıyla çalıştığı için paket sanal makinenin
**içine** kurulmalıdır; gerçek kart ancak sınanabilir. Kaldırmak için: `sudo apt remove di5655-dkms`

## Kaynaktan derleme ve test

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
