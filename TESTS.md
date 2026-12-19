# Перевірки v2 на 4d908c5ec815

19.12.2026. Обидві зміни збиралися як незалежні патчі. Повторно звірено застосування двох файлів format-patch. У тимчасовому індексі Git перші п’ять подань із QUEUE.md накладаються чисто і до, і після п’яти гілок із REVIEWS.md, включно з обома v2. Разом цей набір не завантажували.

## eSPI · b24bf56fca38

Чотири повні збірки Xen з GICV3=y і NEW_VGIC=n пройшли.

| Ціль | DEBUG | GICV3_ESPI |
|---|---|---|
| Arm64 | y | y |
| Arm64 | n | n |
| Arm32 | y | n |
| Arm32 | n | y |

Нативні перевірки з ESPI=y/n підтвердили ширину для host layout і virtual layout. В Arm FVP Base RevC з GICv3.1, 64 eSPI та двома dom0less Linux DomU прочитано GICD_TYPER.

- Звичайний домен — ESPI=0, IDbits=10.
- Домен із 64 eSPI — ESPI=1, IDbits=13.

## vITS · 803b9f4cbe8d

Дві повні збірки Xen Arm64, HAS_ITS=y, DEBUG=y/n. Обидві пройшли в QEMU virt, GICv3, ITS, Cortex-A57, один vCPU.

Перевірка на Arm64 Dom0 для повторення після ребейзу

1. Налаштувати чергу та таблиці, увімкнути ITS із порожньою чергою, вимкнути й дочекатися Quiescent=1.
2. Поставити MAPC і SYNC, виставити CWRITER=64. До ввімкнення CREADR=0 і Quiescent=1.
3. Увімкнути ITS. Дані колекції до читання CREADR залишаються незмінними. Під час опитування CREADR отримано 64 без повторного запису CWRITER. MAPC застосовано.
4. За ввімкненого ITS подати наступний MAPC, CWRITER=96. Зміна колекції видима ще до читання CREADR. Наступне читання повернуло 96.

Це функціональна перевірка на моделях. Конкурентних читачів на кількох vCPU і фізичну плату для v2 не перевіряли.

## Звірка після переїзду

Після відновлення гілок і fetch upstream виконай у клоні з кодом Xen

```bash
git log -1 --oneline xen/staging
git cherry -v xen/staging gic-vgic-espi-idbits
git cherry -v xen/staging gic-vits-enable-cmdq
git diff --check 4d908c5ec815 gic-vgic-espi-idbits
git diff --check 4d908c5ec815 gic-vits-enable-cmdq
```

Для збірок використовували aarch64-linux-gnu- та arm-linux-gnueabihf-. Для ITS потрібна конфігурація з UNSUPPORTED=y. Перед порівнянням перевір фактичні параметри після olddefconfig.
