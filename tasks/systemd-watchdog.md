# Задание: systemd watchdog для XMQ 1.2.2

Репозитории: `~/workspace/xmq_public` (код и документация), `~/workspace/xmq_web_site`
(документация, синхронно по AGENTS.md). SPTK в этой задаче не меняется.

План, который исполняет этот бриф: `~/workspace/xmq_public/doc/MosquittoGapPlan.md`, п. 3
(`Systemd watchdog — 1.2.2`).

## Цель

Пакет ставит systemd-юнит. Сейчас зависший брокер (дедлок, застрявшая запись в Redis,
голодающий поток) живёт до внешнего вмешательства: systemd видит живой процесс и ничего не
делает. После задачи брокер говорит systemd, что жив (`sd_notify`), а юнит получает
`WatchdogSec=30`: зависание превращается в автоматический рестарт с записью в journal.

Вне systemd (`NOTIFY_SOCKET` не задан) — no-op: ни потока, ни сообщений, ни изменений в
поведении. Никакой новой настройки в `xmq_server.conf` не появляется: интервал задаёт юнит,
и это осознанно — watchdog принадлежит тому, кто процессом управляет.

## Что уже есть в коде (проверено)

- `server/main.cpp` — старт: `ServerController xmqServerController(settings);` (~452),
  затем `OSService osService(...); OSService::setServerController(...); return osService.execute();`
  (~540–560). Все ранние выходы (`--version`, `--check-config`, `--clone-node`,
  `--set-password`) до этого места — их трогать не нужно.
- `server/OSService.cpp`: `OSService::execute()` — единственная точка, где процесс живёт:
  `m_controlledServer->startService();` затем цикл `while (!terminationRequested() && ...)`
  с `isStopped(1s)`, обработкой SIGHUP и, в конце, `m_controlledServer->stopService();`
  (~строки 330–380). `runService()` — ветка Windows-сервиса (в Linux не используется).
- `server/ServerController.cpp`: `startService()` (~178) проверяет порты, поднимает control
  interface и Prometheus, затем `startServing(reason)` (~587) создаёт `Server`. Если MQTT не
  поднялся, процесс **специально остаётся жить** с одним control interface — это штатное
  состояние «брокер чинится через веб», а не зависание.
- `IServerController::getServer()` (`server/ServerController.h:207`) — `nullptr`, когда MQTT
  не запущен. `Server::systemStatistics()` (`server/Server.h:485`).
- `server/SystemStatistics.cpp:280 scanMetricsThreadFunction()` — поток, который раз в секунду
  (`m_scanMetricsTerminated.wait_for(true, 1s)`) берёт `m_mutex`, читает глубины очередей,
  `HostMetrics` и публикует изменившиеся `$SYS`-метрики через `m_subscriptionManager`. Это
  единственный существующий «сердцебиение»-контур брокера: если он не идёт, брокер не работает.
- `server/CMakeLists.txt:1` — `FILE(GLOB XMQ_SERVER_FILES CONFIGURE_DEPENDS *.cpp *.h ...)`:
  новые файлы в `server/` подхватываются после переконфигурирования (`cmake .`).
- `test/CMakeLists.txt:6` — тесты тоже GLOB (`ServerTests/*`), новый файл подхватывается.
- `daemon/xmq_server.service` — `Type=simple`, `Restart=always`, `RestartSec=5`,
  `LimitNOFILE=2097152`, `TimeoutStopSec=300`; ставится `daemon/CMakeLists.txt:9` в
  `/etc/systemd/system` и перечислен в `packages/baseline/*.json` (там только пути, новых
  файлов не появляется).

## Решения (не пересматривать без причины)

- **Без libsystemd.** Не линковать и не включать `<systemd/sd-daemon.h>`: пакеты не должны
  получить новую build-зависимость, а брокер собирается и на BSD/Windows. Протокол простой:
  датаграмма `AF_UNIX`/`SOCK_DGRAM` на адрес из `$NOTIFY_SOCKET`, тело — строки `KEY=VALUE\n`.
  Адрес, начинающийся с `@`, — abstract namespace: `sun_path[0] = '\0'`, остальное в
  `sun_path + 1`. Сокет `SOCK_CLOEXEC | SOCK_NONBLOCK`; любая ошибка игнорируется (журнал
  systemd не должен ронять брокер). На `_WIN32` — всё no-op.
- **READY после `startService()`, а не после создания слушателей.** `startService()` — это
  «сделано всё, что можно было сделать»: MQTT поднят либо осознанно не поднят, а control
  interface работает. `STARTING=1` не отправляем (Type=notify ждёт READY, а не STARTING).
- **Heartbeat, а не «просто пинг».** Отдельный поток, который каждые `WATCHDOG_USEC/3`
  отправляет `WATCHDOG=1`, ловил бы только смерть процесса целиком: зависший scan-поток он не
  заметит. Поэтому пинг условный: `SystemStatistics::scanMetricsThreadFunction()` раз в
  секунду инкрементирует атомарный счётчик, а поток watchdog отправляет `WATCHDOG=1` только
  если счётчик вырос с прошлого тика. Нет роста — пинга нет, systemd убивает и рестартует.
  Один атомарный инкремент в секунду — не горячий путь.
- **MQTT не запущен — пингуем безусловно.** Если `getServer() == nullptr` на момент READY
  (брокер не поднялся, работает только control interface), зависать нечему: `watchdog`
  запускается в режиме «без heartbeat» и пингует всегда, иначе systemd убивал бы штатное
  состояние «брокер чинится через веб». Это фиксируется один раз при старте и документируется.
- **`STOPPING=1` перед `stopService()`.** Остановка может занять до `TimeoutStopSec=300`;
  `STOPPING=1` выключает watchdog в systemd, поэтому поток останавливается **до** shutdown, а
  `StopWatchdogSec`/`TimeoutStopSec` не конфликтуют.
- **`Type=notify` в юните.** `systemctl start` возвращается, когда брокер уже принимает, а не
  когда процесс запущен. Это и есть смысл READY.
- **`Restart=always` оставляем.** План предлагает `Restart=on-failure`, но это меняет
  существующее поведение (сейчас рестарт и после чистого выхода) и к watchdog отношения не
  имеет. Меняются только `Type`, `NotifyAccess`, добавляется `WatchdogSec`.
- **Сигнал watchdog — по умолчанию `SIGABRT`.** Не переопределяем: аварийное завершение с
  core/abort-сообщением в journal и есть «доказательство» из плана.

## Объём работ

### 1. Новый класс `server/SystemdNotifier.{h,cpp}`

```cpp
namespace xmq {

/// Счётчик, который брокер двигает раз в секунду; watchdog пингует systemd только пока он растёт.
struct XMQ_EXPORT ServiceHeartbeat final
{
    static void     beat();
    static uint64_t count();
};

class XMQ_EXPORT SystemdNotifier final
{
public:
    static bool available();                              ///< NOTIFY_SOCKET задан и разбирается
    static void ready(std::string_view status);
    static void stopping(std::string_view status);
    static void status(std::string_view text);            ///< STATUS=..., без смены состояния
    static void watchdog();                               ///< WATCHDOG=1
    static std::chrono::milliseconds watchdogInterval();  ///< WATCHDOG_USEC/3; 0 — не задан
    static void startWatchdog(bool requireBrokerHeartbeat);
    static void stopWatchdog();
};

} // namespace xmq
```

Требования к реализации:

- адрес считается один раз (`available()`), но каждое сообщение отправляется отдельной
  датаграммой: systemd принимает и частичные наборы полей;
- `ready()` отправляет `READY=1`, `stopping()` — `STOPPING=1`, обе добавляют `STATUS=`, если
  строка непустая; `mainpid` не отправляем (systemd и так знает PID при `NotifyAccess=main`);
- `watchdogInterval()`: `WATCHDOG_USEC` (микросекунды) / 3, но не меньше 500 мс; переменной
  нет — 0; мусор в переменной — 0. `WATCHDOG_PID`, если задан и не равен `getpid()`, —
  интервал 0 (systemd адресует не нас);
- `startWatchdog()` идемпотентен, запускает `std::thread` с `sptk::Flag`-подобным ожиданием
  (в проекте уже есть `sptk::Flag::wait_for`, см. `SystemStatistics`), интервал 0 — поток не
  запускается и в журнал пишется одна строка «watchdog not configured»;
- при пропуске пинга — не более одной строки в журнал на эпизод («broker scan has not advanced
  for Ns»), повторно — только после восстановления; логгер передаётся в `startWatchdog`
  (`sptk::LogEngine&`) либо берётся из `OSService::m_logger` — на усмотрение исполнителя, но
  без глобального логгера;
- `stopWatchdog()` join'ит поток; вызывается и в `OSService::execute()` перед остановкой, и в
  деструкторе на всякий случай (статический объект).

### 2. Heartbeat в `SystemStatistics`

- В конце каждой итерации `scanMetricsThreadFunction()` (после публикации метрик и uptime,
  ~строка 330) — `ServiceHeartbeat::beat();`.
- Больше ничего в `SystemStatistics` не меняется.

### 3. `OSService::execute()`

В не-Windows ветке:

- сразу после `m_controlledServer->startService();`:
  - `const bool mqttServing = m_controlledServer->getServer() != nullptr;`
  - `SystemdNotifier::ready(mqttServing ? "MQTT broker is serving" : "MQTT broker did not start; configuration interface is up");`
  - `SystemdNotifier::startWatchdog(mqttServing);`
  - одна строка в лог: с интервалом (`watchdogInterval()`), либо что watchdog не настроен.
- при `takeReloadRequest()` — необязательный `SystemdNotifier::status("Reloading extensions")`;
  после reload — обратно `"MQTT broker is serving"`. Без этого можно обойтись.
- перед `m_controlledServer->stopService();` — `SystemdNotifier::stopping("Stopping");` и
  `stopWatchdog()`; так же перед `return RestartExitCode;`.
- Ветку `_WIN32` (`runService()`) не трогать: там всё остаётся no-op.

### 4. Юнит `daemon/xmq_server.service`

- `Type=simple` → `Type=notify`, добавить `NotifyAccess=main` и `WatchdogSec=30` с коротким
  комментарием: READY приходит, когда брокер принимает; heartbeat идёт от scan-потока; при
  зависании systemd шлёт `SIGABRT` и рестартует (`Restart=always`, `RestartSec=5`).
- Комментарий про `STOPPING=1` и `TimeoutStopSec=300`: остановка watchdog не будит.
- `xmq_test_suite.service` не трогать.
- `packages/baseline/*.json` не меняются: новых файлов нет.

### 5. Тесты `test/ServerTests/SystemdNotifierTests.cpp`

На Linux (`#ifndef _WIN32`; иначе `GTEST_SKIP`): поднять `AF_UNIX`/`SOCK_DGRAM` на временном
пути `/tmp/xmq-notify-<pid>.sock`, `setenv("NOTIFY_SOCKET", path, 1)`, читать датаграммы с
`SO_RCVTIMEO`. Обязательно восстановить переменную и удалить сокет в `TearDown` — process-wide
состояние, тесты идут в общем процессе:

- `ready("...")` → датаграмма содержит `READY=1` и `STATUS=...`;
- `stopping("...")` → `STOPPING=1`;
- `watchdog()` → `WATCHDOG=1`;
- `NOTIFY_SOCKET` не задан → `available() == false`, вызовы не падают;
- abstract-адрес `@xmq-test` (по возможности; если платформа не поддерживает — `GTEST_SKIP`);
- `watchdogInterval()`: `WATCHDOG_USEC=30000000` → 10000 мс; отсутствует → 0; `"мусор"` → 0;
- условный пинг: `WATCHDOG_USEC=3000000` (тик 1000 мс), `startWatchdog(true)`, 1.5 с без
  `beat()` → `WATCHDOG=1` не пришёл; после `ServiceHeartbeat::beat()` следующий тик приносит
  `WATCHDOG=1`. Допуски по времени — щедрые (ожидание до 2.5 с), чтобы тест не мигал.

### 6. Документация (синхронно)

- `xmq_web_site` → `src/documentation/InstallDocumentation.jsx`, раздел про systemd (сейчас
  там `systemctl enable --now xmq_server`, ~строка 147): абзац о том, что юнит `Type=notify`
  с `WatchdogSec=30`, зависший брокер перезапускается автоматически, `systemctl status`
  показывает строку состояния, а вне systemd ничего не меняется.
- `xmq_public`: скопировать через `node scripts/sync-documentation.js` из `xmq_web_site`,
  проверить `--check`.
- `CHANGELOG.md`, раздел `## 1.2.2 — unreleased`, `### Added`: пункт про watchdog (без
  обещаний про настройку в конфиге — её нет).

## Критерии приёмки

1. Без `NOTIFY_SOCKET` поведение не меняется: ни потока, ни сообщений, ни строк в логе
   (кроме одной информационной «watchdog not configured» — допустимо).
2. Под systemd `systemctl start xmq_server` возвращается только после READY; `systemctl
   status` показывает `Status: MQTT broker is serving`.
3. `kill -STOP` процесса брокера → через `WatchdogSec` systemd шлёт `SIGABRT`, брокер
   перезапускается; в journal — строка watchdog'а и новый старт. `kill -CONT` не нужен, процесс
   уже убит.
4. Обычная остановка (`systemctl stop`) проходит как раньше, без watchdog-килла: `STOPPING=1`
   до `stopService()`, поток остановлен.
5. Сборка и тесты зелёные; `xmq_unit_tests --gtest_filter="*SystemdNotifier*"` проходит.
6. Документация в двух репозиториях совпадает (`sync-documentation.js --check`).

## Проверка (без стенда и без bench)

1. Юнит-тесты: `make -j8 xmq_server xmq_unit_tests` и
   `./test/xmq_unit_tests --gtest_filter="*SystemdNotifier*:XMQ_Settings*"`.
2. Ручная проверка без systemd (не трогая dev-брокер на 1883/11883): python-скрипт слушает
   `AF_UNIX` датаграммы на `/tmp/notify.sock`, запуск
   `NOTIFY_SOCKET=/tmp/notify.sock ~/.local/bin/xmq_server -c <scratch conf на порту 1884>`,
   ожидаем `READY=1`, затем `WATCHDOG=1` раз в 10 с, по SIGTERM — `STOPPING=1`.
3. Проверка под systemd — на thinker10, отдельным временным юнитом с собственным конфигом и
   портом 1884 (не 1883!): `WatchdogSec=5`, старт, `systemctl status` (строка статуса),
   `sudo kill -STOP $(pgrep -f 'xmq_server -c /tmp/...')`, ожидание рестарта, `systemctl stop`,
   удаление юнита и `daemon-reload`. Dev-брокер и его базу не трогать.

## Ограничения для исполнителя

- Репозиторий `~/workspace/xmq_public` (он же `~/workspace/xmq`), ветка `1.2.2`. SPTK не менять.
- Сборка: `cmake . && make -j8 xmq_server xmq_unit_tests` (кэш уже `Release`; `cmake .` нужен,
  чтобы GLOB увидел новые файлы).
- Коммит в `1.2.2` разрешён по завершении зелёной сборки и тестов; **push не делать**.
- Не запускать `LoadTest/stand_run.py`, `run_scenario_set.py` и вообще стенд — это отдельное
  решение.
- Не трогать: dev-брокер на портах 1883/11883 и его конфигурацию в базе, `LoadTest/results/`,
  `Testing/`, `reports/`, `tasks/ornith-*`, `tasks/qwen-*`,
  `extension/user-database/install-config.cmake`.
- Комментарии в коде — по-английски, в стиле окружающего кода (объясняют «почему», не «что»).
- Если что-то в брифе неоднозначно — выбрать вариант, сохраняющий текущее поведение, и
  записать выбор в отчёт.

## Оценка

Малая: новый файл ~150–200 строк, один атомарный инкремент в существующем потоке, правка
`execute()`, юнит, тесты и абзац документации. Риск — не в коде, а в поведении systemd:
`Type=notify` без READY вешает старт до таймаута, поэтому READY обязан отправляться на всех
путях, включая «MQTT не поднялся».
