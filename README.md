# Xen/Arm · GIC та ITS

Знімок на 19 грудня 2026. Це окрема гілка з нотатками. Код Xen є в 32 робочих гілках. База останньої перевірки — `xen/staging` і `xen/master` на `4d908c5ec815`. Гілки мають різні бази. Форковий `origin/master` відстає.

## На новій машині

```bash
git clone -b handoff/gic-its git@github.com:xakep-amatop/xen.git xen-gic
cd xen-gic
bash restore.sh
git remote add xen https://gitlab.com/xen-project/xen.git
git fetch --no-tags xen master:refs/remotes/xen/master staging:refs/remotes/xen/staging
git worktree add ../xen-arm gic-vgic-clear-queued-edge
```

Якщо джерело — локальний bundle, заміни адресу клону на шлях до нього. Для GitLab використай `git@gitlab.com:xen-project/people/mykola_kvach/xen.git`. Клон має отримати всі гілки. Для вже наявного клону збережи поточну роботу та відкрий гілку нотаток в окремому worktree. Додавати `xen` повторно не потрібно.

Скрипт читає [перелік](branches.txt), звіряє [SHA](tips.tsv) й атомарно створює відсутні локальні гілки з remote-tracking refs. За замовчуванням бере `origin`. Існуючі гілки, робочі файли та налаштування upstream залишає як є. У разі нових комітів на remote попереджає та бере нову вершину для відсутньої гілки.

## Перевірки й статус

- [BUGS.md](BUGS.md) — 49 пунктів за оригінальними номерами та окремі зміни поза цим списком. Для кожного розділено GitHub, подання до xen-devel і прийняття в Xen.
- [KIT.md](KIT.md) — самодостатні тести й команди для збірки. Запускати в каталозі цієї гілки після `bash restore.sh`.

```bash
bash kit/doctor.sh
python3 kit/status.py --live
python3 kit/series.py
python3 kit/native.py
```

## З чого продовжити

1. [Рев’ю і дві v2](REVIEWS.md). Спершу перевірити нові відповіді й останній staging. Обидві v2 є в origin. У xen-devel відправлені v1. У коді Xen дивись `AGENTS.md`, `MAINTAINERS` та `docs/process/sending-patches.pandoc`.
2. [Черга решти змін](QUEUE.md). Першим новим кандидатом є classic GICv2, `7eed1c3d0e89`. Його аналог для new vGIC уже прийнято.
3. [Що тестували](TESTS.md). Знімок містить результати і команди для продовження роботи. Поштових скриньок, особистих чернеток, збірок, дампів і локальних шляхів тут немає.

## Для наступної сесії Codex

> Прочитай README.md, BUGS.md, REVIEWS.md, QUEUE.md, TESTS.md та KIT.md із handoff/gic-its. Спілкуйся українською, повідомлення комітів Xen пиши англійською. Перевір поточний стан Xen і публічні треди. Відрізняй відправлені версії від локальних. Продовжуй з малих, незалежних виправлень. Зберігай старі ревізії перед ребейзом. Не додавай авторський підпис, не публікуй і не надсилай пошту без явної вказівки.

З іншого worktree нотатки можна читати через `git show handoff/gic-its:QUEUE.md`. Гілка нотаток має окрему історію, зливати її з кодом Xen не потрібно.
