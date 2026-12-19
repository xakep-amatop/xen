# Поточні обговорення xen-devel

Перевірено п’ять тредів у lore.kernel.org 19.12.2026. У базі `4d908c5ec815` ці п’ять змін ще не було. Перед новою версією перевір, чи надійшли відповіді.

## Дві v2 на origin після рев’ю

Окремі коміти без залежності один від одного на базі `4d908c5ec815`. До кожного внесено Changes in v2 після роздільника. У xen-devel ці ревізії не відправлено, Signed-off-by для них має додати автор після власної перевірки. Не переносити теги з інших патчів.

1. **`gic-vgic-espi-idbits` · `b24bf56fca38`**. [v1](https://lore.kernel.org/xen-devel/20261210184733.329038-1-mykola_kvach@epam.com/) · [рев’ю Julien Grall](https://lore.kernel.org/xen-devel/255dfc0e-fd1b-48f0-9545-9af46a1cfa95@xen.org/). Повернуто TODO для майбутньої підтримки LPI. Віртуальна конфігурація напряму перевіряє nr_espis за CONFIG_GICV3_ESPI. Host layout без змін. Попередня вершина v1 — `fb43e72a5b0f`.
2. **`gic-vits-enable-cmdq` · `803b9f4cbe8d`**. [v1](https://lore.kernel.org/xen-devel/20261210191952.382937-1-mykola_kvach@epam.com/) · [відповідь Julien Grall 14.12](https://lore.kernel.org/xen-devel/1d7677bd-7261-4090-bf55-02f4b054d936@xen.org/). Обробка команд, поставлених у чергу за вимкненого ITS, перенесена з увімкнення через CTLR на читання CREADR. Якщо vcmd_lock зайнятий, читач отримує атомарне значення вказівника. Перевірку Enabled при визначенні Quiescent залишено. Шлях CWRITER збережено для звичайної роботи без polling. Якщо гість після enable не читає CREADR і не пише CWRITER, така відкладена черга сама не просувається. Справжнє витіснення обробки черги у v2 не реалізовано. Попередня вершина v1 — `dabd6a6b21be`.

## Без змін коду після подання

| Гілка | Статус |
|---|---|
| `gic-its-event-limit` | [v2](https://lore.kernel.org/xen-devel/20261214231530.192611-1-mykola_kvach@epam.com/) містить Reviewed-by від Michal Orzel. |
| `gic-lpi-reuse-hint` | [Michal Orzel дав Reviewed-by 11.12](https://lore.kernel.org/xen-devel/cf6c8c83-51ae-4cf4-8790-a9f77a2b0a6b@amd.com/). Врахувати за наступного подання. |
| `gic-vits-mmio` | [Серія v1](https://lore.kernel.org/xen-devel/20261210175329.241496-1-mykola_kvach@epam.com/). [Julien Grall дав Reviewed-by](https://lore.kernel.org/xen-devel/45d4f646-85b4-47e2-bc1a-2751fef115bd@xen.org/) лише для 1/2 GITS_TYPER. Для 2/2 MPAM у цьому треді тегів не знайшли. 1/2 можна брати окремо. |

## Уже прийнято

- SGI pending для new vGIC — `2fe7709e51`. SGIPENDR — `70a968463a`.
- vITS cleanup — `acfe6e11fe`. BASER — `bc0508cfb9`.
- CLEAR і INV — `41d3c7513f`, `0a4c7cc724`. Redistributor bounds і DT stride — `0ddc4da999`, `4d908c5ec8`.
- Не експортувати всю історію великих гілок через format-patch без перевірки. Усередині є старі ревізії вже прийнятих патчів.
