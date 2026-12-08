# Задание: per-listener security options для XMQ 1.2.2

Репозитории: `~/workspace/xmq_public` (код и документация), `~/workspace/xmq_web_site`
(документация, синхронно по AGENTS.md). SPTK в этой задаче не меняется.

План, который исполняет этот бриф: `~/workspace/xmq_public/doc/MosquittoGapPlan.md`, п. 2
(`Listener-level security options — 1.2.2`), разделы "Where it lands", "Sizing", "Migration".

## Цель

Сейчас у XMQ один глобальный `allow_anonymous` и одна модель аутентификации на все слушатели.
Типичный продакшн хочет обратное: внутренний доверенный слушатель со строгими правилами и
edge-слушатель для недоверенных устройств. После этой задачи слушатель сам задаёт:

- `allow_anonymous` — разрешены ли клиенты без имени на этом порту;
- `protocol_versions` — какие версии MQTT принимаются (`"3,4,5"`, пусто = все);
- `clientid_prefixes` — допустимые префиксы client id (пусто = без ограничения);
- `allow_zero_length_clientid` — принимать ли пустой client id;
- `auto_id_prefix` — префикс для сгенерированного client id.

Отсутствие поля означает «наследовать глобальную настройку» — миграции для существующих
конфигураций нет, поведение по умолчанию не меняется ни на байт.

ACL (`acl_file` в Mosquitto) и TLS-PSK остаются вне этой задачи: ACL пока глобальный
(в плане это допустимо для первой итерации), PSK — п. 5 (1.2.3).

## Решения, принятые до старта (не пересматривать без причины)

- **Assigned Client Identifier входит в объём** (проверено с заказчиком). `Property::
  AssignedClientIdentifier = 0x12` уже есть в `base/Property.h`, `MessageProperties` умеет
  строковые свойства, и CONNACK-свойства собираются в `Server::connectAckProperties()` —
  так что работа в основном соединительная, а не «новый протокол».
- **MQTT 5, пустой client id, Clean Start = 1** → брокер генерирует id, принимает клиента и
  возвращает Assigned Client Identifier в CONNACK.
- **MQTT 5, пустой client id, Clean Start = 0** → отказ `ClientIdentifierNotValid` (0x85):
  возобновлять сессию, имени которой клиент не знает, нечего.
- **MQTT 3.1.1, пустой client id** → только при `allow_zero_length_clientid = true` и
  clean session; сгенерированный id (с `auto_id_prefix`) живёт в сессии, в CONNACK его нет —
  свойства у 3.1.1 не существует.
- **MQTT 3.1, пустой client id** → отказ всегда: спецификация 3.1 требует непустой id.
- **`auto_id_prefix` по умолчанию `auto-`**; сгенерированный id = префикс + 16 hex-символов
  из криптостойкого источника (SPTK `Guid`/`RandomGenerator`, что найдётся в 5.6.24).
- **Признак «id назначен»** хранится в `ConnectMessageParameters` (новое поле
  `bool m_clientIdAssigned {false}`): параметры мутируются при генерации, и CONNACK-писатель
  должен отличать сгенерированный id от присланного клиентом. Без маркера пришлось бы
  угадывать по префиксу, что ломается, если клиент сам прислал id с тем же префиксом.
- **Порядок в CONNECT-пути:** id генерируется в `completeConnectMessage` до
  `getClientSession(clientId)` и до `authenticate()`, чтобы сессия регистрировалась уже под
  сгенерированным именем; `sendConnectAckMessage` добавляет свойство по маркеру.

## Ограничения для исполнителя

- Репозиторий `~/workspace/xmq_public`, ветка `1.2.2`. SPTK не менять.
- Сборка: `make -j8 xmq_server xmq_unit_tests` (кэш уже `CMAKE_BUILD_TYPE=Release`).
- Тесты: `./test/xmq_unit_tests --gtest_filter="*ListenerSecurity*:XMQ_Settings*:ProxyProtocol*"`.
- **Не запускать стенд/bench** (`stand_run.py`, `run_scenario_set.py`) — это отдельное решение.
- Коммит в `1.2.2` разрешён по завершении зелёной сборки и тестов; **push не делать**.
- Документация — синхронно в `xmq_web_site` и `gui-react` (сайт — источник,
  `node scripts/sync-documentation.js --check`).
- Чужие untracked-файлы (`tasks/ornith-*`, `tasks/qwen-*`, `reports/`, `LoadTest/results/`,
  `Testing/`) не трогать.

## Что уже есть в коде (проверено)

**Конфигурация слушателя**

- `xmq.wsdl`, `complexType "Listener"` (~331): поля `id`, `name`, `bind_ip`, `port`, `threads`,
  `protocol`, `whitelist`, `proxy_protocol` (добавлен в 1.2.2, образец для новых полей).
  Генерируется `wsdl2cxx` в `service/CListener.h`: `m_threads` (28), `m_enable` (30),
  `m_whitelist` (31), `m_proxy_protocol` (32) — `sptk::WSString`/`WSBool`/`WSInteger`,
  `isNull()` означает «не задано».
- `server/Settings/ListenerManager.cpp` (~45–55): валидация `proxy_protocol` — образец для
  валидации `protocol_versions` и `clientid_prefixes`.
- `server/Settings/Settings.cpp`: `applyListenersJson` (~311), `listenersJson` (~358),
  `m_connections.m_listener`; слушатели также лежат в `ConfigurationStore` (колонка-строка) и
  round-trip'ятся через CListener автоматически, как `proxy_protocol`.
- Глобальный `allow_anonymous`: `Settings.cpp` ~626–628 (`m_authentication.m_allow_anonymous =
  m_userManager.isAllowAnonymous()`), источник — `UserManager` (`Settings/UserManager.cpp:48`,
  `:127`), управляется через `ControlService` (`:859–874`) и показывается в веб-интерфейсе.

**Приём соединения и слушатель**

- `FastTCPServer::acceptIncoming(connectionType, fd, peer, listenerHost)`
  (`sptk5/net/FastTCPServer.cpp:514`) вызывает `allowConnection(&peer, listenerHost, fd)` —
  здесь уже известен **порт слушателя** (`listenerHost.port()`), и именно здесь читается
  PROXY-заголовок. Ниже вызывается `createConnection(type, fd, peer)` — без `listenerHost`.
- `Server::allowConnection` (`server/Server.cpp:873`), `Server::readProxyHeader` (~874),
  `Server::createConnection` (~1148). Образец «передать решение accept-пути в сессию» уже есть:
  `Server::m_lastProxyHeaders` (map fd → заголовок), `Server.h:528–530`.
- `Server::m_listenerWhitelists` (`Server.h:525–526`) и `m_listenerProxyProtocols`
  (`:529–530`) — map «порт → политика», перестраиваются
  `rebuildListenerWhitelists()` (`Server.cpp:799`) / `rebuildListenerProxyProtocols()` (`:870`)
  при каждом изменении списка слушателей. Новые политики идут тем же путём; лучше один
  `rebuildListenerPolicies()`, чтобы не плодить карты.

**CONNECT и аутентификация**

- `Server::handleConnectMessage` (`Server.cpp:1486`) — выбирает протокол сессии по версии из
  CONNECT (`:1518–1522`), затем `continueConnectAuthentication`.
- `Server::completeConnectMessage` (`:1778`): ветка `AuthDecision::NotHandled` + пустой
  username — единственное место, где решается анонимный доступ
  (`getSettings()->userManager().isAllowAnonymous()`, ~2295–2310). Сюда и должен прийти
  per-listener `allow_anonymous`; именованные клиенты по-прежнему уходят в extensions.
- `Server::authenticate` (`:2208`): проверка client id (`clientId.empty() ||
  size() > 255` → `IdentifierRejected`/`ErrorIdentifierRejected`) — здесь место
  `clientid_prefixes`, `allow_zero_length_clientid`, `auto_id_prefix`.
- `common/mqtt/MessageReader::readConnect` (`common/mqtt/MessageReader.cpp:105–150`) — уже
  отвергает protocol name/level вне 3..5; per-listener `protocol_versions` проверяется после
  разбора CONNECT, когда известен порт слушателя.
- Версия MQTT 5 и пустой client id: спецификация требует вернуть **Assigned Client Identifier**
  (свойство 0x12) в CONNACK. Сейчас в коде такого свойства нет (`common/PublishMessage.h` —
  единственное «Assigned», не про это) — это отдельный подпункт.

**Веб-интерфейс**

- `gui-react/src/screen/Listeners.jsx`: колонки (`:33–51`), редактор с `HelpButton`
  (`:88–99`), валидация whitelist (`:112–124`) — образец для новых полей.
- `gui-react/src/help/ParameterHelp.js`: ключи `listener.proxy_protocol`, `listener.whitelist`
  и т.д. — сюда добавляются `listener.allow_anonymous`, `listener.protocol_versions`,
  `listener.clientid_prefixes`, `listener.allow_zero_length_clientid`,
  `listener.auto_id_prefix`.

**Тесты**

- `test/SettingsTests/Settings.cpp:188–242` — round-trip и валидация `proxy_protocol`
  (null по умолчанию, JSON → CListener → JSON, отказ `v3`). Тот же шаблон для новых полей.
- `test/ServerTests/` — интеграционные тесты на живом сокете (`ProxyProtocolTests.cpp` —
  образец: поднимает Suite-брокер на отдельном порту).

## Ключевое проектное решение: как слушатель доходит до CONNECT

Соединение создаётся без `listenerHost` (`createConnection` получает только fd и peer), а
CONNECT обрабатывается уже в сессии. Варианты:

1. **Запоминание порта по fd в accept-пути** (рекомендуется): в `allowConnection` записать
   `m_connectionListeners[fd] = listenerHost.port()`; в `createConnection` забрать запись (как
   это уже делает `m_lastProxyHeaders`) и положить в `ServerConnectionExt` (новое поле
   `listenerPort()`) или в `ClientSessionData`. Никаких изменений SPTK, никаких лишних
   системных вызовов, одна запись в map на коннект.
2. `getsockname()` в `createConnection` — один syscall на соединение, зато нет второй карты и
   утечки записей при исключении.
3. Протянуть `listenerHost` в `createConnection` — изменение подписи SPTK-виртуалки
   (потребует SPTK-релиза) — не в этой задаче.

Резолв политики: map `порт → ListenerSecurity` (новый маленький struct: `optional<bool>
allowAnonymous`, `bitset<8> versions`, `vector<string> clientIdPrefixes`, `bool
allowZeroLengthClientId`, `string autoIdPrefix`), строится один раз при изменении слушателей.
CONNECT-путь делает один lookup по порту сессии в `Server::completeConnectMessage`/`authenticate`;
на горячем пути сообщений (PUBLISH/SUBSCRIBE) ничего не добавляется.

Если порт в map отсутствует (соединение принято не слушателем — например, тестовый сокет),
действует глобальная политика — ровно сегодняшнее поведение.

## Объём работ

### 1. Конфигурация (wsdl + settings)

- `xmq.wsdl`, `complexType Listener`: добавить `minOccurs="0"` элементы
  - `allow_anonymous` (`xsd:boolean`; отсутствует = наследовать глобальный),
  - `protocol_versions` (`xsd:string`, `^(|3(,4)?(,5)?|4(,5)?|5)$` — проверить regex),
  - `clientid_prefixes` (`xsd:string`, comma-separated),
  - `allow_zero_length_clientid` (`xsd:boolean`; отсутствует = false, сегодняшнее поведение),
  - `auto_id_prefix` (`xsd:string`; отсутствует = `auto-`).
  Перегенерировать `service/CListener.*` (`wsdl2cxx`, `CMakeLists.txt:544`).
- `ListenerManager.cpp`: валидация значений с понятными сообщениями (образец —
  `proxy_protocol`: «v1, v2 или none»). `protocol_versions` — только 3,4,5 без повторов;
  пустая строка = все. `clientid_prefixes` — непустые элементы без пробелов.
- `Settings.cpp`: ничего специального, если используется round-trip CListener; проверить
  `listenersJson`/`applyListenersJson` и колонку БД тестом (как для `proxy_protocol`).
- `xmq_server.conf` и `.template`: закомментированный пример всех полей на одном слушателе.

### 2. Сервер: резолв и хранение политик

- `Server.h`: `struct ListenerSecurity` + `m_listenerSecurity` (map порт → политика) под
  `shared_mutex`, по образцу `m_listenerWhitelists`; `m_connectionListeners` (fd → порт) —
  если выбран вариант 1.
- `Server.cpp`: заполнение в `allowConnection`; сборка карты в `rebuildListenerSecurity()`,
  вызов из тех же мест, где сейчас `rebuildListenerWhitelists()`/`rebuildListenerProxyProtocols()`
  (старт, ListenerControl add/modify/delete, reload конфигурации).
- `ServerConnectionExt`/`ClientSessionData`: поле «порт слушателя», доступное сессии
  (`listenerPort()`), проставляется в `createConnection` до `ClientSession::factory`.
- `completeConnectMessage` (~2295): анонимная ветка берёт `allow_anonymous` из политики
  слушателя; `nullopt` → глобальный `UserManager::isAllowAnonymous()`. Лог отказа дополняется
  портом слушателя.
- `authenticate` (`:2208`): перед проверкой на пустоту —
  - `clientid_prefixes`: непустой список и clientId не начинается ни с одного префикса →
    `IdentifierRejected` (v5) / `0x02` (v3.1.1), лог «client id does not match the listener's
    prefixes»;
  - `allow_zero_length_clientid` + пустой id + clean session → сгенерировать
    `auto_id_prefix + <случайный суффикс>`; для v5 — вернуть Assigned Client Identifier в
    CONNACK (см. подпункт ниже), для v3.1.1 — просто использовать сгенерированный id;
  - `allow_zero_length_clientid` = false (по умолчанию) — сегодняшний отказ.
- Версия протокола: в `completeConnectMessage` (после того как версия разобрана, а порт
  известен) сравнить с `protocol_versions` слушателя; недопустимая — CONNACK
  `UnsupportedProtocolVersion` (v5) / `0x01` (v3.1.1), затем закрыть соединение, лог с портом.
  Позднее закрытие после CONNACK — сознательно: клиент должен увидеть причину, а не обрыв.

### 3. MQTT 5: Assigned Client Identifier (в объёме)

- `common/ConnectMessage.h`: поле `m_clientIdAssigned` в `ConnectMessageParameters`.
- `Server::completeConnectMessage` (`Server.cpp:1778`): при пустом client id и v5 —
  проверить clean start (0 → `ClientIdentifierNotValid`), сгенерировать id, записать в
  параметры, поставить маркер; та же генерация для 3.1.1 при `allow_zero_length_clientid`.
- `Server::sendConnectAckMessage` (~1432): если маркер стоит — `ackProperties->setProperty(
  Property::AssignedClientIdentifier, clientId)`. Свойства CONNACK уже пишутся
  `appendConnectAckToBuffer`; отдельного кода в writer не требуется.
- Тесты: unit на запись/чтение CONNACK с 0x12 (`test/Message/MessageWriter_MQTT5Tests.cpp`
  — образец) и server-тест: CONNECT v5 с пустым id и Clean Start=1 → CONNACK 0x00 с
  Assigned Client Identifier, сессия зарегистрирована под ним; Clean Start=0 → 0x85.

### 4. Веб-интерфейс

- `Listeners.jsx`: поля в редакторе (allow_anonymous — select «inherit/yes/no»; protocol_versions
  — текст с подсказкой `3,4,5`; clientid_prefixes — текст; allow_zero_length_clientid — select
  «inherit/no/yes»; auto_id_prefix — текст), колонки или компактные sub-labels в таблице.
- `ParameterHelp.js`: пять новых ключей с объяснением наследования.
- Валидация на клиенте — та же, что в `ListenerManager` (сообщение об ошибке до отправки).

### 5. Тесты

Settings (`test/SettingsTests/Settings.cpp`, по образцу proxy_protocol):
- все новые поля по умолчанию `isNull()`;
- JSON → CListener → JSON round-trip каждого поля;
- отказ: `protocol_versions = "2"`, `"3,3"`, `"3,4,6"`; пустой префикс в списке;
- глобальный `allow_anonymous` без per-listener полей грузится как раньше.

Server (`test/ServerTests/ListenerSecurityTests.cpp`):
- слушатель с `allow_anonymous=false` + глобальный true: анонимный CONNECT отвергнут только
  на этом порту, на втором (inherit) — принят;
- `protocol_versions="4,5"`: CONNECT 3.1 отвергнут CONNACK 0x01, 3.1.1/5 приняты;
- `clientid_prefixes="dev-,test-"`: `dev-1` принят, `prod-1` отвергнут;
- `allow_zero_length_clientid=true` + clean session: пустой id принят, сессия получает
  сгенерированный id с `auto_id_prefix`;
- `allow_zero_length_clientid=false`: пустой id отвергнут (сегодняшнее поведение);
- незаданные поля: поведение идентично текущему (регрессионный тест).

### 6. Документация (синхронно)

- `xmq_web_site` (источник) + `xmq_public/gui-react`: страница Setup, раздел про слушателей —
  таблица новых полей и правило наследования; отдельная страница не нужна, достаточно раздела
  (в отличие от PROXY, здесь нет нового протокола).
- `CHANGELOG.md` (раздел `## 1.2.2 — unreleased`).
- Проверить `scripts/sync-documentation.js --check` после правок.

## Критерии приёмки

1. Существующая конфигурация без новых полей загружается и ведёт себя ровно как в 1.2.1
   (регрессионный тест).
2. `allow_anonymous`, `protocol_versions`, `clientid_prefixes`, `allow_zero_length_clientid`,
   `auto_id_prefix` действуют **только** на своём слушателе; второй слушатель с inherit
   сохраняет глобальное поведение.
3. Отказ виден клиенту как MQTT reason code, а не как молчаливый обрыв; в логе — порт
   слушателя и причина.
4. ListenerControl (add/modify/get) сохраняет и возвращает все поля; GUI их редактирует и
   round-trip'ит через БД.
5. Внутренние связи (cluster, bridges) не затронуты: они используют TLS-слушатели с
   inherit-политикой.

## Риски

- **Единая модель в ClientSession.** Главный риск, как и в плане. Снимается тем, что политика
  резолвится один раз в CONNECT по порту, а не «протаскивается» через все слои; до CONNECT
  сессия ничего не решает.
- **Горячий путь.** Один lookup по map на CONNECT (не на сообщение); карта под shared_mutex,
  читается копией-указателем, как whitelist.
- **Cluster link.** `username == "cluster"` обрабатывается до аутентификации (`Server.cpp:1810`);
  per-listener лимиты версий на TLS-порту могут отрезать кластер, если оператор сузит
  `protocol_versions`. Документировать: кластерные соединения — MQTT 5 (проверить фактическую
  версию и добавить в тест/документацию).
- **Пустой client id и v5.** Без Assigned Client Identifier спецификация нарушается; либо
  реализовать свойство, либо явно ограничить фичу 3.1.1 (см. подпункт 3).
- **Сохранённые сессии.** Политика привязана к соединению, а не к сохранённой сессии; при
  reconnect на другой слушатель действует политика нового слушателя. Задокументировать.

## Оценка

Средняя: 1–2 недели, включая тесты и документацию. Механика конфигурации — как у
`threads`/`whitelist`/`proxy_protocol`; риск сосредоточен в CONNECT-пути (`completeConnectMessage`
и `authenticate`), где сейчас зашита одна глобальная модель.

## План проверки на стенде

Пункт не влияет на производительность (один lookup на CONNECT), поэтому полный bench-набор не
нужен. Достаточно:
1. `xmq_unit_tests --gtest_filter="*ListenerSecurity*:XMQ_Settings*"`.
2. Живой тест: два слушателя на thinker10 (1883 inherit и 11884 с `allow_anonymous=true`),
   анонимный CONNECT на оба, `protocol_versions` на третьем порту.
3. Smoke-набор стенда (`Scenario-Set-Smoke.txt`) — только как проверка, что CONNECT-путь не
   сломан.
