# Задание для Qwen: перевод bash-скриптов XMQ на Python, этап 2

Репозиторий: `~/workspace/xmq_public`, ветка `1.2.1`.
Продолжение `tasks/qwen-port-bash-to-python-stage1.md`.

## Состояние на начало этапа 2

Этап 1 закрыт и проверен владельцем:

- `LoadTest/broker_versions.py`, `make_ip_addresses.py`, `remove_ip_addresses.py` заменили
  `.sh`-версии; `.sh` удалены; установка, документация и `expected-removals.txt` обновлены.
- Паритет со старыми скриптами подтверждён прогоном на подставных `ip`/`ping`/`sudo`/`ssh`:
  те же stdout/stderr, те же коды возврата, тот же набор `ip addr add|del` и `ping`.
- Владелец дополнительно поправил три расхождения, **не откатывать и не «упрощать»**:
  1. при ошибке `ip addr add|del` код возврата берётся у самой команды, а не 1;
  2. отсутствующая программа печатается как `<имя>: command not found` и даёт код 127
     (раньше молча падало);
  3. на неизвестный флаг печатается `Unknown option: ...` и полный список опций, а не одна
     строка usage.
- `xmq_runner/run_setup.cpp.save` удалён; если он появится снова — это черновик владельца,
  его не трогать.
- Решено владельцем: RPM уже объявляет зависимость от python3 сам (отдельная настройка не
  нужна), `.py`-хелперы остаются \*nix-only, run-файлы становятся Python-скриптами. Подробнее —
  раздел «Уже решено владельцем».

Цель этапа 2 и следующих: убрать bash из **клиентской** цепочки стенда — один язык на все
инструменты, проверяемость без root и без стенда, отсутствие склейки команд в строку.
Платформенные ветки в коде сохраняются (Windows-бэкенды IP-скриптов уже есть), но **установка
`.py`-хелперов остаётся \*nix-only**: `IF (NOT WIN32)` в `LoadTest/CMakeLists.txt` не трогаем,
Windows-путь пока не включаем. `xmq_runner` и `stand_run` остаются Linux-инструментами
(posix_spawn, `/sys`, systemd, ssh).

## Что осталось и что с этим делать

| Скрипт | Объём | Вердикт |
|---|---|---|
| `run_load_test.sh` | 197 строк, клиент, запускает `xmq_scn` | **Задание C, делать первым.** Последний bash в клиентской цепочке. |
| `run_scenario_set.sh` | 729 строк, парсит лог и пишет record | **Задание D, только после C.** Много `awk`; приёмка — побайтное совпадение record. |
| `stand_run.sh` | 480 строк, профиль, restart, ssh, systemd | **Задание E, после D.** Run-файлы при этом становятся `.run.py`. |
| `agent_run.sh`, `regression.sh` | 114 и 117 строк, обёртки над `stand_run.sh` | Вместе с E, тонкими обёртками. |
| `restart_broker.sh`, `set_persistence.sh` | серверные хелперы (`--restart-cmd`, `--setup-cmd`) | Не портировать: выполняются на хосте брокера, Linux-only, вызываются по ssh как есть. |
| `aws_campaign.sh`, `tls_p2p_campaign.sh`, `brokers_tls_setup.sh`, `AWS/chaos-systemd-node.sh`, `Cluster/*.sh` | кампании и кластер | Не отдавать Qwen: ssh, openssl, pgrep, платформы AWS; ошибка стоит измерений. |
| `setup/brokers.conf/*/*_install.sh`, `docker/*.sh`, `start_new_branch.sh`, `distclean.sh`, `install_local_packages.sh`, `init_environment_*.sh` | установка/сборка/примеры окружения | Не портировать. `init_environment_*.sh` задаёт переменные окружения — Python читает их из `os.environ` без изменений. |

## Сквозные правила (дополняют правила этапа 1)

1. Python 3, только стандартная библиотека; `subprocess.run([...], shell=False)`; никаких
   `os.system`, `bash -c` и склейки команд в строку.
2. Сохранять тексты сообщений, порядок строк, формат вывода и коды возврата **дословно**.
   `run_scenario_set.py` пишет публикуемые record'ы: любое отличие в пробеле — дефект.
3. Платформенное — в отдельную функцию с `platform.system()`: `resource` (ulimit), `/proc`,
   `ip`, `sysctl`, `sudo` существуют только в Linux-ветке и импортируются внутри неё.
4. Не менять значения по умолчанию и имена переменных окружения: их используют
   `init_environment_aws.sh`, `aws_campaign.sh`, `stand_run.sh` и run-файлы.
5. Не трогать незакоммиченные изменения владельца в `client/`, `scenario/`, `xmq_runner/*`
   (диалоги, формы, `run_setup.cpp`), `LoadTest/results/`. В `xmq_runner/` разрешено ровно то,
   что требует задание: список скриптов в `xmq_runner/CMakeLists.txt` и строка `exec` в
   `run_file.cpp`.
6. Документация — синхронно в `~/workspace/xmq_public` и `~/workspace/xmq_web_site`.
7. Не коммитить, не пушить, не запускать опубликованные наборы на стенде (см. «Запрещено»).

---

## Задание C: `run_load_test.py`

Заменить `LoadTest/run_load_test.sh`. Это клиентский вход: проверить доступность брокера,
при необходимости применить тюнинг ОС, поднять вторичные адреса, запустить `xmq_scn`.

### Состояние на 2026-12-04 13:30

В рабочем дереве уже есть незакоммиченный `LoadTest/run_load_test.py` (331 строка) и правки
вокруг него. Они **не приняты**: известны четыре дефекта, каждый надо закрыть и показать
в отчёте, прежде чем считать C сделанным.

1. `usage()` — сырая f-строка, скопированная из bash-heredoc: `${XMQ_CLIENT_SUBNET:-172.31.14}`
   в строках 20, 22, 23 и `${XMQ_SERVER_HOST:-}` и т.п. в 38-41 Python пытается вычислить.
   `run_load_test.py --help` падает с `NameError`. Текст справки должен печататься, подстановки
   значений — обычные `%s`/`.format` с вычисленными значениями.
2. `import resource` на верхнем уровне (строка 7) — по правилу 3 он импортируется внутри
   Linux-ветки, иначе модуль не импортируется там, где `resource` нет.
3. `LoadTest/CMakeLists.txt`: `LIST(APPEND XMQ_SCN_FILES ".../remove_ip_addresses.py")` —
   copy-paste, добавляет `run_load_test.py`. Из-за этого `remove_ip_addresses.py` не попадает
   в установку, а `run_load_test.py` значится дважды.
4. `run_load_test.sh` пока не удалён из дерева, и в `LoadTest/README.md` остались следы
   полупереименования: строка 5 (`The main script is run_load_test.sh`), строка 8 и пункт
   Contents без обратных кавычек (`- run_load_test.sh — main entry point; runs xmq_scn`).
   Удаление `.sh` и миграция README — часть C.

Отдельно: посторонняя правка в `~/workspace/xmq_web_site/src/documentation/TestingDocumentation.jsx`,
которая объявляла `.sh` «рекомендуемым методом, заменяющим старый .py», откачена —
направление обратное, и в документации побеждает `.py`. Не возвращать.

### CLI (совместимость важнее красоты)

Ловушки, на которых легко потерять совместимость:

- **`-h` — это `--host`, а не справка.** У `argparse` `-h` по умолчанию занят: создать парсер
  с `add_help=False`, справку повесить только на `--help`.
- `-s` — это **`--scenario`**, а `-x` — `--payload-size`. В тексте старой справки написано
  `-s, --payload-size`; это ошибка справки. Реализовать как в коде (`-x`), а текст справки
  исправить и упомянуть в отчёте.
- Позиционный аргумент с расширением `.json` — тоже сценарий.

Опции и значения по умолчанию (в скобках — переменная окружения):

```
-i, --id-prefix PREFIX        (XMQ_CLIENT_PREFIX, vm1-)
-s, --scenario FILE           (100K-Connections-2500-rate.json)
--iface IFACE                 (автоопределение у make_ip_addresses.py)
--subnet SUBNET               (XMQ_CLIENT_SUBNET, 172.31.14)
--prefix-len N                (24)
--first OCTET                 (XMQ_CLIENT_FIRST, 150)
--count N                     (XMQ_CLIENT_COUNT, 29)
--skip-ip-setup
--apply-sysctl
-R, --progress                (включён)
--no-progress
--output MODE                 (runner|terminal)
-v, --verbose
-h, --host HOST               (XMQ_SERVER_HOST)
-p, --port N                  (XMQ_SERVER_PORT, 1883)
-u, --user NAME               (XMQ_CLIENT_USER)
-P, --password PASSWORD       (XMQ_CLIENT_PASSWORD)
-r, --connection-rate N
-q, --qos N                   (1)
-x, --payload-size N
-k, --keep-alive SECONDS
--duration SECONDS
--max-inflight N
--help
```

### Поведение (по шагам, как в bash-версии)

1. Если хост не задан ни `-h`, ни окружением — `Could not read server hostname from <scenario>`
   в stderr, код 1 (текст странный, но он есть в старой версии; менять его без владельца нельзя).
2. Проверить TCP-доступность `<host>:<port>` с таймаутом 5 с. В bash это `timeout 5 bash -c
   ": >/dev/tcp/..."`; в Python — `socket.create_connection(timeout=5)`. Неудача:
   `Cannot reach <host>:<port> — is xmq_server running on the server host?`, код 1
   (тире — именно U+2014).
3. `--apply-sysctl` (только Linux, на других платформах — строка в stderr и продолжение):
   `sysctl -w net.ipv4.ip_local_port_range="1024 65535"`, `net.ipv4.tcp_tw_reuse=1`,
   `net.ipv4.tcp_max_tw_buckets=2000000`, `fs.nr_open=2000000`. Под root напрямую, иначе
   через `sudo` (как в IP-скриптах: если `os.geteuid() != 0`).
4. `ulimit -n 2000000` (только Linux): `resource.setrlimit(RLIMIT_NOFILE, ...)`, попытка
   поднять и soft, и hard; при неудаче — то же предупреждение, что сейчас:
   `   warning: could not raise ulimit -n to 2000000 (current: N); set LimitNOFILE in a systemd unit or /etc/security/limits.conf`.
   `import resource` — только внутри Linux-ветки.
5. Адреса (если не `--skip-ip-setup`): вызвать `make_ip_addresses.py` рядом с собой аргументами
   `-s -p -f -c` и, если задан, `-i`; при `-v` — ещё `-v`. Ненулевой код возврата — выход с ним.
   Если `--skip-ip-setup`: один раз прочитать адреса интерфейса и посчитать отсутствующие.
   Никаких `grep -q` в конвейере (это тот самый SIGPIPE-баг). Для этого добавить в
   `make_ip_addresses.py` публичную функцию `existing_addresses(iface=None, subnet=...)`
   (приватные `_existing_addrs_*` остаются как есть). Сообщение при нехватке:
   `<N> of the <count> source addresses <subnet>.<first>-<last> are not configured; drop --skip-ip-setup or run make_ip_addresses.py first`, код 1.
6. `bind_mask = "<subnet>.<first>/<prefix_len>"`, затем аргументы `xmq_scn` **в текущем порядке**:
   `--scenario`, `--bind-to-interfaces`, `--id-prefix`, затем `-h`, `-p`, `-u`, `-P`,
   `--connection-rate`, `--qos`, `--payload-size`, `--keep-alive`, `--duration`, `--output`,
   `--progress` (только если прогресс включён и `--output` не `runner`), `--max-inflight`,
   `--verbose`. Пустые значения не передаются.
7. `XMQ_SCN_EXTRA`: разбить по пробелам (как bash без кавычек: `value.split()`) и дописать в
   конец. Никакого `shlex` — поведение должно совпасть с `${VAR}` без кавычек.
8. Напечатать `Executing:  xmq_scn <args через пробел>` — **два пробела** после двоеточия, и
   запустить `xmq_scn` из `PATH`. Код возврата — код `xmq_scn`.

### Правки вокруг

- Удалить `LoadTest/run_load_test.sh`.
- `LoadTest/CMakeLists.txt`: исключить `.sh` по образцу остальных, добавить `.py`.
- `xmq_runner/CMakeLists.txt` (`runnerScripts`): `run_load_test.sh` → `.py`.
- `packages/baseline/expected-removals.txt`: `usr/local/share/xmq/run_load_test.sh`.
- `LoadTest/run_scenario_set.sh` строка 627: `bash "$SCRIPT_DIR/run_load_test.sh"` →
  вызов `run_load_test.py` (на этапе C .sh ещё существует — править всё равно, чтобы не
  было двух источников правды).
- `LoadTest/aws_campaign.sh` (gitignored, но локальный): `.sh` → `.py`, `chmod +x` для `.py`.
- Документация: `LoadTest/README.md`, `STAND-RUNBOOK.md`, `1M-Connection-Test-Plan.md`,
  `setup/README.md`; зеркально `xmq_web_site/src/...` если текст про клиент есть в вебе.
- В `--help` исправить `-s, --payload-size` на `-x, --payload-size`.

### Проверка (без брокера, обязательна в отчёте)

Собрать во временном каталоге подставные программы и положить каталог первым в `PATH`:
`xmq_scn` (печатает свой argv, по одному аргументу на строку, и выходит 0), `ip`, `ping`,
`sysctl`, `sudo`, `ssh` (no-op). Затем прогнать **старую и новую** версию на матрице и
сравнить argv `xmq_scn`, stdout и код возврата:

- значения по умолчанию (все переменные окружения сняты);
- все override'ы сразу;
- сценарий позиционным аргументом и через `-s`;
- `--output runner`, `--no-progress`, `-v`;
- `XMQ_SCN_EXTRA="--use-cpu-affinity"`;
- значения из переменных окружения;
- закрытый порт (сообщение и код 1);
- `--skip-ip-setup` при нехватке адресов (сообщение и код 1).

`ip addr add` и `sysctl` не выполняются ни разу: `--skip-ip-setup` или подставной `ip`.

---

## Задание D: `run_scenario_set.py`

Только после зелёного C. Этот скрипт — производитель публикуемых record'ов; приёмка —
**побайтное** совпадение результата.

### Состав

Переносить функция за функцией, сохраняя имена и порядок, тексты — дословно:

- `summarise` — медиана по таблице последней фазы (`/^Scenario:/` сбрасывает накопление),
  предпочтение строке `p50`/`Median`, иначе пересчёт с отбрасыванием первой и последней
  строки; вывод `<median> <samples> <low> <high> <xmq_scn|dropped|kept>`.
- `extract_block` — фильтр таблицы сценария по регулярке `interval_row` (сохранить как есть,
  с `[ \t]`), плюс строки `Percentiles`, `p*`/`max`, `Total`, `Average`, `Reconnects`,
  обнуление `p50`/`Median`, замена заголовка `Scenario:` на имя из set-файла.
- `memory_block`, `add_memory_column` — привязка сэмплов CPU/RSS к интервалам таблицы.
- `nic_counters` — `/proc/net/dev`, поля rx_fifo_errors и tx_dropped (только Linux; на других
  платформах — пусто, как при неуказанном `--nic`).
- `progress_shortfall` — `tr '\r' '\n'`, последний маркер `(n/m)`, вывод `n of m`.
- `write_record` — точный макет: `Server:   `, `Version:  `, `Host:     `, `Client:   `,
  `Started:  `, `Total execution time: HH:MM:SS` / `Elapsed so far: `, `Campaign status:
  passed|failed`, блок notes, пустая строка, строка про restart, пустая, заголовок Summary,
  пустая, `  Scenario                              p50      Samples`, линия из символов
  `─` (U+2500) той же длины, что в скрипте, строки `  %-36s %8s %9s`, блок времён сценариев,
  три пустых строки перед первым блоком и одна между блоками. Запись атомарная: временный
  файл рядом, затем rename.
- `start_broker_stats` / `read_broker_stats` — ssh-сэмплер **остаётся bash**: heredoc
  исполняется на хосте брокера через `ssh <host> '... bash -s'`, а не на клиенте, и это
  Linux-хост стенда, который не портируется. Переносить нужно только клиентскую часть: запуск,
  чтение `samples`, обработку `error`.
- Запасной путь через `$SYS`, когда `--stats-host` не задан.
- Основной цикл: set-файл (`#`, пустые строки, имена относительно каталога set-файла),
  `--setup-cmd` и `--restart-cmd` с `XMQ_SCENARIO`, ожидание `--wait-for`, `--out`,
  `--record` после каждого сценария, `--allow-no-stats` и отказ без него, итоговый код.

### CLI

Перенести 1:1: `--setup-cmd`, `--restart-cmd`, `--allow-no-stats`, `--stats-host`,
`--stats-process`, `--wait-for HOST[:PORT]`, `--output`, `--nic`, `--out`, `--record`,
`--version`, `--broker`, `--server-note`, `--client-note`, `--note` (повторяемый),
`-h/--help`, позиционный set-файл, `--` и всё после него — в `run_load_test.py` без изменений.
Замечание: `-h` здесь действительно справка (в отличие от `run_load_test`).

### Правки вокруг

- Удалить `.sh`; `LoadTest/CMakeLists.txt`; `xmq_runner/CMakeLists.txt`; `expected-removals.txt`.
- `LoadTest/stand_run.sh` строка 401 (`cmd=("$SCRIPT_DIR/run_scenario_set.sh" ...)`),
  `tls_p2p_campaign.sh` строка 126, `aws_campaign.sh` строки 260 и 361.
- Документация и `STAND-RUNBOOK.md` (там разобраны `--restart-cmd`, `--stats-host`, record).

### Проверка: golden replay (обязательна)

Взять реальные логи клиента из `LoadTest/results/raw/**/<scenario>/<scenario>.log`
(например, прогоны `2026-11-29-1719-xmq1.2.1-bench`). Для каждого сценария сделать подставной
`xmq_scn`, который печатает сохранённый лог байт в байт (включая `\r` прогресс-бара) и
выходит 0. Прогнать старую и новую версию с одинаковыми аргументами:

```
run_scenario_set <set> --restart-cmd true --wait-for 127.0.0.1:1 --nic <iface>
   --out /tmp/X --record /tmp/X/record.txt --version 1.2.1 --broker XMQ \
   --server-note "test" --client-note "test" -- --skip-ip-setup --skip-progress
```

Сравнить `record.txt` **побайтно** (`cmp`), а также лог в `--out` и код возврата. Обязательные
случаи: полный набор из 3 сценариев, сценарий без таблицы (нет результата), падение `xmq_scn`
(статус-строка), набор без `--record`, `--stats-host` с подставным `ssh`, который создаёт
`/tmp/xmq_broker_stats/samples` с известными строками.

Стенд, брокер, systemd и настоящий `xmq_scn` для этой проверки не нужны.

---

## Задание E: `stand_run.py` и run-файлы (после D)

`stand_run.sh` — процедура стенда, а не механический порт: профиль `bench-<version>`,
остановка чужих брокеров, readiness/preflight, имя каталога результата, `--file` →
`file_results.py`, и правило AGENTS.md о том, что опубликованный набор запускается только им.

Связанное ограничение: `xmq_runner` пишет run-файл как `.run.sh` с `exec .../stand_run.sh`
(`run_file.cpp` строки 519-546) и запускает его напрямую через `posix_spawn`
(`run_control.cpp`), полагаясь на shebang. Решением владельца run-файлы становятся
**Python-скриптами** (`<stamp>.run.py`), а не bash:

- содержимое — тот же человекочитаемый список флагов, но `#!/usr/bin/env python3` и
  `os.execv("<...>/stand_run.py", ["stand_run.py", *flags, *sys.argv[1:]])`; запуск файла
  по-прежнему «и есть весь прогон», а аргументы, дописанные `run_control.cpp` (интерфейс,
  политика restart, `--out`, `--results-dir`), приходят последними, как и раньше;
- побочная выгода: значение вида `--password 'Secret#123'` больше не нужно экранировать —
  это отдельный элемент списка, а не строка для shell;
- загрузчик принимает **оба** расширения: `.run.py` (новые файлы) и `.run.sh` (старые и любые
  сохранённые владельцем); `.sh` исполняется как есть, без переписывания. Обновить места, где
  `.run.sh` зашит: `run_file.cpp` (создание имени, строки 519-546), `stand_runner.cpp`
  (фильтр каталога, строки 3628 и 3720; имя в диалоге, 3750/3834; текст справки, 2210),
  `run_file.h` (комментарии и `runFilePath`), `run_form.cpp` — только если там упоминается имя;
- `stand_run.sh` на один релиз остаётся обёрткой `exec .../stand_run.py "$@"`, чтобы старые
  `.run.sh` и внешние вызовы не сломались; в следующем релизе удаляется вместе со строкой в
  `expected-removals.txt`;
- `run_control.cpp` разбирает строки лога по префиксу `stand_run: ` — префикс продолжать
  печатать дословно.

`agent_run.sh` и `regression.sh` — тонкие обёртки (nohup/tee/status-файл); переносятся вместе
с E, поведение и пути логов не меняются.

### Проверка E

- `stand_run.py --dry-run` и `--help` совпадают по тексту с `.sh` (кроме имён файлов).
- `agent_run.py` в режиме, который не запускает набор, пишет те же пути и статус.
- Настоящий прогон на стенде выполняет владелец; Qwen — только `--dry-run`.

---

## Уже решено владельцем (Qwen не пересматривает)

1. **RPM и python3**: зависимость от python3 в RPM уже объявляется — решение владельца,
   отдельная настройка не нужна, `packages/CMakeLists.txt` в RPM-ветке не трогать. `.deb`
   (`CPACK_DEBIAN_PACKAGE_DEPENDS "python3"`) и FreeBSD (`lang/python3`) объявляют явно и
   остаются как есть.
2. **`.py`-хелперы остаются \*nix-only**: `IF (NOT WIN32)` в `LoadTest/CMakeLists.txt` не
   трогать, Windows-backend'ы в коде сохраняются как задел, но в пакет для Windows не входят.
3. **Run-файлы становятся Python-скриптами** (`<stamp>.run.py`); `.run.sh` поддерживаются
   загрузчиком, `stand_run.sh` живёт один релиз как обёртка. Детали — в задании E.

## Приёмка этапа

- `grep -rn "run_load_test\.sh\|run_scenario_set\.sh"` по репозиторию не находит ничего,
  кроме `expected-removals.txt`, исторических логов в `results/raw/` и комментариев-пояснений.
- `cmake .` конфигурируется; в установку попадают `.py`, соответствующие `.sh` — нет.
- Матрица паритета C и golden replay D приложены к отчёту целиком (команды и diff/cmp).
- Ни один прогон не трогал реальный брокер и не писал в `LoadTest/results/`.

## Запрещено

- Коммит, пуш, `git add`, правка чужих незакоммиченных файлов, «заодно» переименования и
  переформатирование.
- Запуск `stand_run.sh`/`stand_run.py` с `--version` (опубликованный набор) и вообще любой
  запуск, перезапускающий брокер на thinker11; `sudo sysctl`, `sudo ip addr add` на стенде.
- Запись в `LoadTest/results/` (включая `results/raw/`).
- Новые зависимости, `shell=True`, `bash -c` в новом коде; перенос серверных bash-сниппетов
  (`$SYS`-сэмплер, `set_persistence.sh`, `restart_broker.sh`) в Python.
- Изменение значений по умолчанию, формата record, текстов сообщений и кодов возврата.
