# Задание для Qwen: перевод bash-скриптов XMQ на Python, этап 1

Репозиторий: `~/workspace/xmq_public`, ветка `1.2.1`.
Цель всей работы: постепенно заменить bash-скрипты загрузочного стенда на Python, чтобы
инструменты работали на Windows вместе с портированным `xmq_runner`. Этап 1 — два небольших,
механических порта. Оркестрационные скрипты (`stand_run.sh`, `run_scenario_set.sh`,
`run_load_test.sh`) в этот этап **не входят**: они определяют измерительный инструмент и требуют
отдельного разбора.

## Общие правила порта

1. Python 3, только стандартная библиотека. Никаких `pip`-зависимостей.
2. Скрипт должен импортироваться и запускаться на Linux, macOS и Windows. Всё
   платформозависимое — в отдельной функции с явной проверкой `platform.system()`, а не в
   случайных местах.
3. Никакого `os.system` и никакой склейки команд в строку. Только
   `subprocess.run([...], check=..., capture_output=True, text=True, encoding="utf-8")`,
   `shell=False`. Это же требование делает возможным тестирование через подмену программ в `PATH`.
4. Никаких bash-конструкций и Linux-only модулей (`fcntl`, `pwd`, `grp`, `resource`, `termios`)
   без платформенной ветки.
5. Сохранить поведение: те же флаги (короткие **и** длинные), значения по умолчанию, тексты
   сообщений, коды возврата и формат вывода. Длинные флаги, которые уже обещает документация
   (`--iface`, `--subnet`, `--first`, `--count`, `--prefix-len`), должны заработать.
6. `argparse` с `-h/--help`; путь в `usage` — имя файла, а не абсолютный путь.
7. Shebang `#!/usr/bin/env python3`, файл исполняемый (`chmod +x`).
8. Все мутирующие команды должны иметь `--dry-run`: печатать, что было бы сделано, и ничего не
   менять. Это нужно и для проверки без root, и для Windows-ревью.
9. Текст в UTF-8, переводы строк `\n`; ANSI-цветов и Unicode-рамок не добавлять.
10. Не коммитить и не пушить. Не переформатировать соседний код. Не трогать
    `xmq_runner/run_setup.cpp.save` (untracked-черновик владельца).
11. Документация: правки в `~/workspace/xmq_public` и в `~/workspace/xmq_web_site` делаются
    синхронно, если текст пользовательский. Это требование AGENTS.md.

## Что можно поручить Qwen, а что нет

| Скрипт | Объём | Вердикт |
|---|---|---|
| `broker_versions.sh` | маленький, только чтение | **Да, задание A.** Нет мутаций, легко проверяется подставными программами. |
| `make_ip_addresses.sh`, `remove_ip_addresses.sh` | маленькие, есть мутации и платформенные команды | **Да, задание B.** Нужен `--dry-run` и отдельные Linux/Windows-бэкенды. |
| `run_load_test.sh` | средний, запускает `xmq_scn` | Позже, после A и B. Слишком близко к измерению, нужен разбор. |
| `run_scenario_set.sh` | большой, парсит лог и пишет record | Позже, отдельным этапом с проверкой на реальном прогоне. |
| `stand_run.sh`, `agent_run.sh` | средние, ssh/systemd/профили | Не отдавать Qwen: это процедура стенда, а не механический порт. |
| `aws_campaign.sh`, `tls_p2p_campaign.sh`, `brokers_tls_setup.sh` | большие, кампании | Не отдавать. |
| `Cluster/test_cluster.sh`, `Cluster/chaos_run.sh` | большие, ssh/openssl/pgrep | Не отдавать. |
| `docker/*.sh` | обвязка Dockerfile | Не портировать: `ENTRYPOINT` должен остаться shell-скриптом. |
| `start_new_branch.sh` | релизная процедура | Не отдавать: ошибка стоит выпуска. |
| `distclean.sh`, `install_local_packages.sh` | тонкие обёртки над `make` | Порта нет смысла: выигрыша для Windows нет. |

---

## Задание A (сделать первым): `broker_versions.py`

Заменить `LoadTest/broker_versions.sh` на `LoadTest/broker_versions.py`. Скрипт только читает
версии брокеров и печатает строки, которые вставляются в файлы результатов.

### Поведение

CLI:

```
broker_versions.py                  # брокеры на этой машине
broker_versions.py -H <host>        # по ssh на удалённой машине
broker_versions.py -s EMQX          # только один брокер
```

- `-H/--host HOST` — выполнять команды через `ssh -o ConnectTimeout=10 -o BatchMode=yes HOST <cmd>`.
- `-s/--server NAME` — фильтр без учёта регистра; неизвестное имя — пустой вывод, код 0.
- `-h/--help` — справка, код 0.
- Неизвестный флаг — сообщение `Unknown option: ...` в stderr, справка, код 1.

Источники версий (порядок и запасные варианты сохранить):

- **XMQ**: `xmq_server --version`; если пусто — `xmq_server --help`, первая строка, шаблон
  `^XMQ Server (.*)$`.
- **EMQX**: `dpkg-query -W -f=${Version} emqx`; иначе `emqx_ctl status`, шаблон `v([0-9][0-9.]*)`.
- **Mosquitto**: `dpkg-query -W -f=${Version} mosquitto`; иначе `mosquitto -h 2>&1`, шаблон
  `^mosquitto version ([0-9.]*)`.
- **NanoMQ**: `dpkg-query -W -f=${Version} nanomq`; иначе `nanomq --version 2>&1`, шаблон
  `[0-9]+\.[0-9]+\.[0-9]+`.

Вывод для найденного брокера — ровно:

```
Server:   XMQ
Version:  1.2.1

```

(три пробела после `Server:`, два после `Version:`, пустая строка в конце).
Ненайденный брокер не печатается и не считается ошибкой. Итоговый код — всегда 0.
`dpkg-query` на Windows отсутствует: это не ошибка, просто следующий источник/брокер.

### Требования к реализации

- Локальные команды запускать списком, без `bash -c`; удалённые — через `ssh`.
- Подавлять stderr источников, как это делает `2>/dev/null` в bash.
- Разбор версий — обычные `re`-шаблоны; не тащить `sed`.
- Если `ssh` не найден, а задан `-H`, — понятная ошибка в stderr и код 1.
- На Windows без `-H` скрипт просто ничего не находит и завершается с кодом 0.

### Правки вокруг

- Удалить `LoadTest/broker_versions.sh`.
- `LoadTest/CMakeLists.txt`: исключить `broker_versions.sh` (по образцу `preflight.sh`) и
  добавить `broker_versions.py` в устанавливаемые файлы.
- `packages/baseline/expected-removals.txt`: добавить
  `usr/local/share/xmq/broker_versions.sh` с комментарием, что в 1.2.1 он заменён на `.py`.
- `LoadTest/README.md`: заменить упоминания `broker_versions.sh` (строки 19-25 и список
  содержимого) на `broker_versions.py`.
- `xmq_runner/CMakeLists.txt` (`runnerScripts`) — только если файл там перечислен; сейчас его
  там нет, поэтому не трогать.

### Проверка

```bash
python3 -m py_compile LoadTest/broker_versions.py
python3 LoadTest/broker_versions.py --help
python3 LoadTest/broker_versions.py; echo "exit=$?"
```

Затем — проверка без реальных брокеров: создать во временном каталоге подставные исполняемые
файлы `xmq_server`, `emqx_ctl`, `mosquitto`, `nanomq`, `dpkg-query`, положить каталог первым в
`PATH` и убедиться, что:

- находится каждый брокер и печатается точный формат;
- работает запасной источник, когда основной пуст;
- `-s emqx` печатает только EMQX;
- отсутствие всех брокеров даёт пустой вывод и код 0.

Вывод проверок приложить к отчёту.

---

## Задание B (после зелёного A): IP-скрипты

Заменить `LoadTest/make_ip_addresses.sh` и `LoadTest/remove_ip_addresses.sh` на `.py`.
Эти скрипты добавляют/убирают вторичные адреса, на которых `xmq_scn` распределяет клиентов.

### CLI и значения по умолчанию

```
make_ip_addresses.py      -i/--iface  -s/--subnet  -p/--prefix-len (alias --prefix)  -f/--first  -c/--count  -v/--verbose  -h/--help
remove_ip_addresses.py    -i/--iface  -s/--subnet  -p/--prefix-len (alias --prefix)  -f/--first  -c/--count  -h/--help
```

Значения по умолчанию: subnet `10.0.1`, prefix `24`, first `101`, count `14`.
Обязательно поддержать длинные формы: они уже обещаны в `README.md`, `STAND-RUNBOOK.md` и
`stand_run.sh` (там сейчас даже напечатана неработающая подсказка с `--iface`).

### Поведение (сохранить дословно)

Автовыбор интерфейса:

1. интерфейс, у которого уже есть адрес в подсети `subnet.` (первый найденный);
2. иначе — интерфейс маршрута по умолчанию, пропуская `tun`, `tap`, `ppp`, `wg`;
3. иначе — ошибка `Could not autodetect an interface for <subnet>.0/<prefix>; pass -i <iface>`,
   код 1.

`make`:

- прочитать существующие адреса интерфейса один раз (никаких `grep -q` в конвейере и
  связанных с SIGPIPE ложных промахов);
- для каждого отсутствующего адреса параллельно послать один ping с таймаутом 1 с;
- если адрес отвечает — не добавлять, напечатать в stderr
  `  WARNING: <ip> already answers on the network (in use by another host) - skipping`,
  запомнить в список конфликтов;
- иначе добавить `ip addr add <ip>/<prefix> dev <iface>` (через `sudo`, если не root);
- в конце, если конфликты есть, напечатать в stderr
  `Skipped N address(es) already in use by other hosts: <список>`;
- прогресс: `Adding or verifying N addresses <subnet>.<first>-<last>/<prefix> to <iface>..`,
  при `-v` — `  added ...` и `  ... already present on ..., skipping`.

`remove`:

- напечатать `Removing N addresses <subnet>.<first>-<last>/<prefix> from <iface>`;
- отсутствующий адрес — `  <ip>/<prefix> not present on <iface>, skipping`;
- иначе `ip addr del <ip>/<prefix> dev <iface>` (через `sudo`, если не root).

Код возврата: 0 при успехе (конфликты — предупреждение, не ошибка), 1 при невозможности
определить интерфейс или при ошибке добавления/удаления.

### Windows

- интерфейс: `netsh interface ipv4 add address "<iface>" <ip> <mask>` и
  `netsh interface ipv4 delete address "<iface>" <ip>`;
- маска из префикса (для 24 — `255.255.255.0`);
- ping: `ping -n 1 -w 1000 <ip>`;
- автовыбор интерфейса: PowerShell
  `Get-NetIPAddress -AddressFamily IPv4` / `Get-NetRoute -DestinationPrefix 0.0.0.0/0`,
  выбрать интерфейс с адресом в подсети, иначе маршрут по умолчанию, пропуская туннели;
- команды, требующие администратора, на Windows выполняются напрямую (UAC-повышение — забота
  вызывающего), `sudo` не использовать;
- если платформа не Linux и не Windows — понятная ошибка в stderr, код 1.

Windows-ветку нельзя проверить в этом окружении: она должна быть изолирована, читаема и
помечена в отчёте как «требует проверки владельцем на Windows».

### `--dry-run`

Обязателен для обоих скриптов: печатает те же строки, что и реальный запуск, но вместо
`sudo ip ...` / `netsh ...` пишет `would run: ...` и не меняет сетевые настройки. Ping при
`--dry-run` можно не выполнять (тогда конфликты не обнаруживаются — так и написать в `--help`).

### Правки вокруг

- Удалить оба `.sh`.
- `LoadTest/CMakeLists.txt`: исключить `.sh`-имена, добавить `.py`.
- `packages/baseline/expected-removals.txt`: две строки
  `usr/local/share/xmq/make_ip_addresses.sh` и `usr/local/share/xmq/remove_ip_addresses.sh`.
- `LoadTest/run_load_test.sh`: вызывать `make_ip_addresses.py`; текст подсказок обновить.
- `LoadTest/stand_run.sh`: строка 326 — подсказка `./make_ip_addresses.py ...`.
- `xmq_runner/run_setup.cpp`: `loadTestDirectory() / "make_ip_addresses.py"`; аргументы
  `-i -s -f -c` остаются короткими и совместимыми.
- `xmq_runner/CMakeLists.txt` (`runnerScripts`): заменить `make_ip_addresses.sh` на `.py`.
- `LoadTest/README.md`, `LoadTest/STAND-RUNBOOK.md`, `LoadTest/setup/README.md`,
  `LoadTest/1M-Connection-Test-Plan.md`.
- `gui-react/src/documentation/TestingDocumentation.jsx` и зеркально
  `~/workspace/xmq_web_site/src/documentation/TestingDocumentation.jsx`,
  `~/workspace/xmq_web_site/src/pages/XMQ_tests_environment.jsx`.

### Проверка

```bash
python3 -m py_compile LoadTest/make_ip_addresses.py LoadTest/remove_ip_addresses.py
python3 LoadTest/make_ip_addresses.py --help
python3 LoadTest/make_ip_addresses.py -i lo -s 127.0.0 -f 2 -c 2 --dry-run
python3 LoadTest/remove_ip_addresses.py -i lo -s 127.0.0 -f 2 -c 2 --dry-run
```

Дополнительно — с подставным `ip` в `PATH` (печатает заданный вывод, ничего не делает) и
подставным `ping`: проверить автовыбор, «already present», конфликт, длинные флаги и коды
возврата. Реальный `sudo ip addr add` на thinker10 выполняет владелец, не Qwen.

---

## Общая приёмка этапа

- `grep -rn "broker_versions\\.sh\\|make_ip_addresses\\.sh\\|remove_ip_addresses\\.sh"` по
  `xmq_public` не находит ничего, кроме `expected-removals.txt` и исторических файлов в
  `LoadTest/results/`.
- `cmake .` конфигурируется без ошибок; в установке появляются `.py` и нет соответствующих `.sh`.
- Оба скрипта запускаются на Linux и не падают на импорте; `--help` и `--dry-run` работают.
- В отчёте: что сделано, вывод проверок, что осталось на владельца (реальный запуск с `sudo`,
  проверка Windows, `make install`, коммит).

## Windows и установка: решение владельца, не Qwen

Сейчас `LoadTest/CMakeLists.txt` ставит все скрипты только под `IF (NOT WIN32)`, поэтому даже
уже портированные `preflight.py` и `stand_readiness.py` на Windows не устанавливаются. Чтобы
порт имел смысл для Windows, этот запрет придётся снять для `.py`-файлов (оставив его для
`.sh`), но это меняет состав пакета и должно быть отдельным осознанным решением владельца.
Qwen в рамках этапа 1 **не трогает** `IF (NOT WIN32)`; он только добавляет `.py` в списки
установки по образцу `preflight.py`. Вопрос выносится в отчёт.

## Дорожная карта следующих этапов (не делать сейчас)

1. `run_load_test.py` — запуск `xmq_scn`, флаги, `ulimit`/sysctl только на Linux, вызов
   IP-скрипта. Нужен разбор с владельцем: это уже измерение.
2. `run_scenario_set.py` — разбор лога, record, CPU/RSS, `Reconnects`. Большой, но текстовый;
   после стабилизации `run_load_test.py`.
3. `stand_run.py` и run-файлы `xmq_runner` — отдельный этап вместе с Windows-путём запуска
   (сейчас `xmq_runner` генерирует bash-скрипт `*.run.sh`, это придётся менять).
4. `agent_run.sh` — либо остаётся Linux-only обёрткой, либо становится частью `stand_run.py`.

## Запрещено

- Коммит, пуш, `git add`, изменение чужих незакоммиченных файлов.
- Правка `stand_run.sh`, `run_scenario_set.sh`, `run_load_test.sh` сверх указанных строк.
- Новые зависимости, `shell=True`, вызовы `bash -c` в новом коде.
- Изменение значений по умолчанию, текстов существующих сообщений и кодов возврата.
- «Заодно» переименования, форматирование, удаление комментариев с объяснением причин.
