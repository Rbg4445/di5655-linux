# DI5655 donanım notları

## Kimlik

| Alan | Değer | Kaynak |
|---|---|---|
| Vendor / Device | `125D:2898` (ESS Technology ES2898) | `DI5655Drv.exe` içindeki `mdmv90.inf`, `pci.ids` |
| Subsystem | `148D:1030` (Digicom Systems) | aynı INF: `%DI5655% = Modem0,PCI\VEN_125D&DEV_2898&SUBSYS_1030148D` |
| Kardeş model DI5651 (V.92) | `125D:2898`, `148D:1062` | aynı INF |

INF ve Readme, DI5655'i "V.90" olarak adlandırır. `es56tpi.sys` içindeki `+MS`
listesinde V92 de vardır. V.92 etiketli DI5655'in aynı kimliği kullandığı
gerçek bir karttan doğrulanmadı.

## Kaynaklar

| Ofset (BAR0, I/O port) | Genişlik | İşlev | Durum |
|---|---|---|---|
| `+0x0` | 16 bit | IDMA adres | bilinen (`IDMA_ADD = iobase`), genişlik varsayım |
| `+0x2` | 8 bit | kontrol: sırayla `0`, `0x10`, `0` yazmak DSP'yi resetler | bilinen |
| `+0x4` | 16 bit | IDMA veri | bilinen (`IDMA_DATA = iobase + 4`), genişlik varsayım |

Bilinenlerin kaynağı: `essserial_hw.c`, `essserial_pci.c`
(github.com/jefftrull/ESS-2898-Audio-Modem-Driver).

- `es56tpi.sys` yalnızca `READ/WRITE_PORT_*` import eder, `MmMapIoSpace`
  import etmez: gerçek kart MMIO kullanmıyor görünüyor.
- Varsayımlar: BAR0 boyutu (16), adresin otomatik artması, PCI sınıfı.
- `test_real=1` IDMA adresinin 14. bitinin veri belleğini seçtiğini varsayar
  (ADSP-218x düzeni) ve iki alanı da dener. Program belleği sözcük başına iki
  erişim istiyorsa ilk satırın tutmaması kartın bozuk olduğunu göstermez.
- `BAR1` tamamen uydurmadır, yalnızca QEMU cihazında vardır (veri, ahize,
  taşıyıcı ve zil).

## Mimari

Kartta UART yoktur. DSP firmware'i her açılışta ana makineden yüklenir; AT
komutları ve modem denetimi de ana işlemcide çalışır. Bu yüzden AT katmanı
QEMU cihazında değil, sürücüdedir (`driver/di5655_at.c`).

## Lisans uyarısı

- `essserial_hw.c` GPL değildir; kod kopyalanmadı, yalnızca register bilgisi alındı.
- Creative lisansı `es56tpi.sys` için tersine mühendisliği kısıtlar (madde 10).
  Bu projede INF, import tablosu ve metin dizeleri incelendi.
- DSP firmware'i de telif altındadır, depoya konmamalıdır.
