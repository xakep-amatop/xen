# Перевірки з чистого клону

Запускай із кореня `handoff/gic-its` на Linux. Гілки з кодом читаються через Git. Можна залишатись у цьому worktree, навіть якщо поруч ведеться розробка. Враховуються тільки закомічені зміни. Збірки, тимчасові файли та логи потрапляють у `out/`, який Git ігнорує.

## Перший запуск

```bash
bash restore.sh
bash kit/doctor.sh
python3 kit/status.py --live
python3 kit/series.py
python3 kit/native.py
```

`doctor.sh` перевіряє команди, запуск QEMU і кількість локальних гілок. Нічого не встановлює. Для нативних тестів вистачить Git, Python 3 і C-компілятора. Для крос-збірок та QEMU типовий набір пакетів Debian/Ubuntu включає `build-essential git python3 perl flex bison gcc-aarch64-linux-gnu gcc-arm-linux-gnueabihf device-tree-compiler qemu-system-arm`. Потрібна файлова система, на якій можна виконувати зібрані програми.

## Що вже є на сервері

- `python3 kit/status.py` порівнює локальні SHA з останніми відомими `origin/*`, без мережі.
- `python3 kit/status.py --live` читає SHA напряму через `git ls-remote`. Параметр `--remote xen_gitlab` вибирає інший налаштований remote.
- Після `git fetch xen` можна додати `--upstream xen/master`. У стовпці PATCHES значення 2/4 означає, що у двох із чотирьох комітів немає еквівалента за patch-id. Це підказка для рев’ю, не остаточний висновок про мерж. Merge-коміти пропускаються. Зірочка означає відмінність від знімка в tips.tsv.
- Якщо клон отримано з bundle, його origin за замовчуванням вказує на файл. Для перевірки GitHub додай окремий remote і вибери його через `--remote`.

## Черга і підготовка патчів

`kit/series.py` перевіряє накладання в тимчасовому індексі, не перемикаючи гілки. Типово він перевіряє перші п’ять подань і п’ять тем з рев’ю в обох порядках на базі 4d908c5ec815. Для великих гілок із merge-комітами вказуй конкретні коміти в потрібному порядку через @SHA. Окремо заданий @SHA завжди перевіряється. Для лінійних гілок скрипт пропускає еквівалентні патчі на базі.

```bash
python3 kit/series.py --base xen/staging
python3 kit/series.py --base xen/staging gic-vgic-clear-queued-edge gic-vgic-init-unwind @7a951b5266
python3 kit/series.py --base xen/staging --three-way codex/gic-vits-lpi-intids-after-v3
```

Для експорту конкретних патчів достатньо штатного Git. Запускати з каталогу цієї гілки після перевірки SHA.

```bash
git format-patch -1 gic-vgic-clear-queued-edge -o out/sgi
git format-patch --cover-letter -2 gic-vgic-init-unwind -o out/unwind
git format-patch -1 7a951b5266 -o out/mapc
git format-patch -v2 -1 gic-vgic-espi-idbits -o out/espi
git format-patch -v2 -1 gic-vits-enable-cmdq -o out/cmdq
```

Ці команди нічого не надсилають. Звір адресатів та авторські підписи перед відправленням.

## Нативні тести

У `kit/native.py` сім сценаріїв, вісім запусків. `idbits` перевіряє ESPI=y/n, `classic` і `new` перевіряють прибирання після відмови алокатора. Далі йдуть `mapc`, `hint`, `events` та `its_frame`. Запускаються фрагменти коду Xen із локальними моделями апаратури. Після рефакторингу функцій може знадобитися оновити їх виділення із C-коду.

```bash
python3 kit/native.py mapc
python3 kit/native.py mapc --ref gic-vits-command-writes
python3 kit/native.py idbits --ref gic-vgic-espi-idbits
```

## Збірка й QEMU

`kit/build.sh REF [classic|espi|its|new] [arm64|arm32] [debug|release]` будує окреме дерево із git archive, перевіряє фактичну конфігурацію і виводить шлях до Xen. ITS потребує Arm64. Типово використовує чотири процеси. Змінні JOBS, CROSS_COMPILE й QEMU дозволяють обрати інші інструменти.

```bash
kit/build.sh gic-vgic-init-unwind new arm32 release
JOBS=6 kit/qemu.sh sgi
kit/qemu.sh cmdq
MODE=release kit/qemu.sh cmdq
```

`qemu.sh` сам збирає Xen та маленький тестовий Dom0. Linux Image, rootfs та initrd для QEMU не потрібні. Вимагає PASS від гостя та штатної зупинки Xen. Другим аргументом можна передати інший Git ref. Для вже зібраного образу передай XEN замість ref.

| Аргумент | Типова гілка | Перевірка |
|---|---|---|
| `sgi` | `gic-vgic-clear-queued-edge` | SGI pending, змішаний запис PPI та наступний SPI |
| `active` | `gic-vgicv2-private-active` | Active для SGI та PPI на двох vCPU |
| `ppi` | `gic-vgicv2-ppi-disable` | Вимкнення й повторна доставка PPI |
| `source` | `gic-vgicv2-sgi-source` | Два джерела SGI, три vCPU |
| `cmdq` | `gic-vits-enable-cmdq` | Відкладений MAPC під час CREADR і звичайний CWRITER |

## Arm FVP, за наявності моделі

Для цього окремого тесту потрібні FVP Base RevC, DTB плати, Arm64 Linux Image, initrd.cpio.gz із командами BusyBox, статична libc для AArch64, cpio, gzip і dtc. Ці зовнішні файли не входять у Git. Вкажи власні шляхи у FVP, DTB, IMAGE та INITRD.

```bash
xen_image=$(kit/build.sh gic-vgic-espi-idbits espi arm64 debug)
XEN="$xen_image" kit/fvp-espi.sh
```

Очікувано один DomU повідомляє IDbits=10 без eSPI, інший — IDbits=13 із 64 eSPI. Для наступної сесії збережи шлях до serial log і SHA з файлу revision поруч із каталогом obj.
