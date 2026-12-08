# Задание: PROXY protocol v1/v2 для XMQ 1.2.2

Репозитории: `~/workspace/xmq` (код, ветка на базе `1.2.1`), `~/workspace/xmq_public`
(документация и тесты стенда — синхронно по AGENTS.md).

План, который исполняет этот бриф: `~/workspace/xmq_public/doc/MosquittoGapPlan.md`, п. 1
(`PROXY protocol (v1 and v2) — 1.2.2`), разделы "Where it lands", "Sizing", "Test plan".

## Цель

Послушатель может быть помечен как стоящий за прокси-балансировщиком (`proxy_protocol`).
При подключении первым блоком приходит PROXY-заголовок (v1 или v2), из него извлекаются
истинные адрес и порт клиента, и они подменяют адрес сокета во всех дальнейших решениях:
whitelist, ACL по IP, `$SYS`-статистика, журнал. MQTT-хендшейк (включая TLS) начинается
**после** consumption заголовка; заголовок читается как недоверенный вход.

## Что уже есть в коде (проверено)

- **Точка приёма:** `Server::createConnection()` (`server/Server.cpp`, ~1006) —
  `sptk::FastTCPServer` (SPTK, вне этой задачи) отдаёт сокет и `sockaddr_in* peer`.
  `FastTCPServer::createConnection()` (`sptk5/net/FastTCPServer.h:249`) — virtual,
  `Server` переопределяет его: здесь и вставляется чтение PROXY-заголовка **до** создания
  соединения. `allowConnection()` (`server/Server.cpp:829`) проверяет whitelist по
  `peer->sin_addr.s_addr` — whitelist должен смотреть на реальный адрес.
- **Хранение адреса:** `sptk::ServerConnection::m_address` / `parseAddress()` — адрес
  приёма печатается в логе и живёт в соединении; подмена должна быть видна сессии.
- **Конфигурация слушателей:** `CListener` в `xmq.wsdl` (complexType `Listener`, строка 331)
  → генерируется `wsdl2cxx` в `service/CListener.h` (поле `m_whitelist` как образец).
  JSON-файл `xmq_server.conf` → `CConnections::m_listener` (`Settings.cpp`,
  `applyListenersJson`/`listenersJson`, ~311/358); слушатели также хранятся в строке БД
  (`ConfigurationStore`, колонка `m_listeners`) и в web-интерфейсе.
- **Whitelist:** `server/Settings/Settings.cpp` (`IpWhitelist`, ~939), `Server::rebuildListenerWhitelists()`
  (~799) и `allowConnection()` — ключ по порту.
- **Web UI:** `~/workspace/xmq_public/gui-react/src/screen/Listeners.jsx` — колонки и
  редактор слушателей; добавить поле `proxy_protocol` и HelpButton.
- **Тесты:** `test/SettingsTests/` ( googletest, отдельная цель `xmq_unit_tests`,
  `add_subdirectory(test EXCLUDE_FROM_ALL)` в `CMakeLists.txt:584`).

## Объём работ

### 1. Парсер — в SPTK (`~/workspace/sptk5/code`)

Класс `sptk::ProxyProtocol` (новый файл `sptk5/net/ProxyProtocol.h/.cpp`, рядом с
`Proxy.h`/`HttpProxy.h`; тесты в `test/tests/net/ProxyProtocolTests.cpp`):

- `parseV1(const char* buffer, size_t& consumed)` → `struct ProxyHeader { bool valid; Family; src; dst; srcPort; dstPort; }`.
  Формат `PROXY TCP4 10.1.1.1 10.1.1.2 55555 8888\r\n` (до 107 байт, заканчивается `\r\n`);
  отвергать: неверную сигнатуру, неверный семейство/числа, отсутствие `\r\n` в пределах 107 байт.
- `parseV2(...)` — `PROXY` + `\x00\x00...` (12 байт сигнатура, включая `PROXY`), TLV-блоки:
  `PP2_TYPE_PROXY` (адреса), `PP2_TYPE_CMD` — `LOCAL` принимается: адресов клиента в нём нет,
  заголовок помечается «use local addresses», сессия берёт адрес сокета (решение принято:
  health-checks прокси не должны отваливаться, поведение безопасное); `PP2_TYPE_SSL`
  (CN, ALPN — как строки, валидировать UTF-8, дубликаты TLV отклонять). Ограничение:
  заголовок не длиннее 215 байт (макс. v1 107).
- Malformed input — ошибка (`sptk::Exception`), соединение закрывается. Это security-поверхность:
  тесты на обрезанные/переполненные/дублирующиеся заголовки обязательны (см. план: CVE Mosquitto v2).
- Парсер не знает ничего про XMQ: чистые функции "прочитать заголовок из потока/буфера →
  sockaddr + consume".
- Сборка SPTK: `~/workspace/sptk5/code` (cmake + make), затем XMQ подхватывает через
  `~/.local/include/sptk5` и `~/.local/lib`.

### 2. Интеграция (реализовано так, см. ниже)

- **Чтение заголовка — в `Server::allowConnection()`**, а не в `createConnection()`:
  `FastTCPServer::acceptIncoming()` вызывает `allowConnection()` до построения соединения и
  до TLS-пути, а signature был расширен третьим параметром (принятым сокетом). Так whitelist
  видит адрес устройства из заголовка, а не прокси (критерий 1), и TLS-хендшейк гарантированно
  стартует после consumption заголовка (критерий 2).
- Прочитанный заголовок хранится в `Server::m_lastProxyHeaders` (map по fd сокета);
  `createConnection()` забирает его оттуда и подставляет адрес сессии через
  `sptk::ServerConnection::setProxyPeer()`.
- Требование PROXY по слушателям — `Server::m_listenerProxyProtocols` (port → Version),
  как уже сделано для `m_listenerWhitelists`.
- WebSocket/TLS-слушатели: заголовок читается до upgrade/TLS (тот же путь `allowConnection`).

### 3. Конфигурация и UI

- `xmq.wsdl` → поле `proxy_protocol` (`xsd:string`, enumeration `none|v1|v2`, optional, default `none`).
- Перегенерировать `service/CListener.*` (`wsdl2cxx`, см. `CMakeLists.txt:544`).
- `Settings.cpp`: валидация значения (как `IpWhitelist::isValid`), JSON-сохранение слушателей
  (`listenersJson` — автоматически через unload/load CListener, проверить), колонка БД.
- `gui-react/src/screen/Listeners.jsx` + локализация help-ключей (`listener.proxy_protocol`).
- `xmq_server.conf` / `.template` — пример с прокомментированным полем.

### 4. Тесты

- `test/SettingsTests/ProxyProtocolTests.cpp` (парсинг: valid v1/v2, truncated, oversized,
  duplicate SSL TLV, non-UTF-8, LOCAL command).
- Интеграционный тест с фейковым прокси (сырой TCP-клиент в `test/integration/` или
  `ClientTest`): отправка заголовка перед CONNECT, проверка что ACL/whitelist видит реальный IP.
- Опционально: docker-compose с HAProxy (в плане упомянут — можно отложить, если дорого).

### 5. Документация (синхронно в обоих репозиториях)

- `~/workspace/xmq_public`: ручка/маниал слушателя, `~/workspace/xmq_web_site` — соответствующая страница.
- `CHANGELOG.md` (раздел `## 1.2.2 — unreleased`), `doc/news/` по желанию.

## Статус реализации (обновлено после code review)

**Готово:**
- ✅ Парсер в SPTK с тестами (27 тестов, все проходят).
- ✅ Интеграция в XMQ (`Server::allowConnection()`, `Server::createConnection()`).
- ✅ Конфигурация и UI (поле `proxy_protocol` в слушателях).
- ✅ Документация в `CHANGELOG.md` и `ParameterHelp.js`.
- ✅ Живой тест на thinker10 подтвердил работу.

**Осталось:**
- ⏳ Коммит и пуш (по запросу пользователя).

### Страница документации по PROXY protocol (12:00)

Создана и подключена в обоих репозиториях. Сайт (`xmq_web_site`) — источник, скрипт
`scripts/sync-documentation.js` сверяет копию в интерфейсе XMQ (проверено: `--check` проходит).

- `xmq_web_site`: `src/documentation/ProxyProtocolDocumentation.jsx` (текст страницы),
  `pages.js` (пункт «PROXY Protocol», якоря), `Documentation.jsx` (экран),
  `src/pages/XMQ_doc_proxy_protocol.jsx` + роут `/xmq_doc_proxy_protocol` в `App.js`,
  `public/sitemap.xml`.
- `xmq_public`: те же файлы `gui-react/src/documentation/` (синхронизированы с сайтом).

Разделы страницы: как работает; v1; v2; настройка слушателя (включая таймаут 3 s);
соображения безопасности; диагностика отказов. Сборка сайта (`npm run build`) прошла,
`build/xmq_doc_proxy_protocol.html` пререндерится.

### Исправления после review (11:00–11:45)

**Блокер 1 — семантика поля `len` в v2:**
- `len` — это байты после 16-байтного фиксированного заголовка (адреса + TLV вместе).
- Полный заголовок = `16 + len`.
- TLV-область = `[16+addressLength, 16+len)`, не «всё, что осталось в буфере».
- Добавлены тесты на oversize/undersize `len` и на то, что байты после заголовка не съедаются.

**Блокер 2 — `read()` съедал лишнее:**
- `ProxyProtocol::read()` использует `Socket::peek()` (MSG_PEEK) для определения размера заголовка.
- Буфер получает заголовок, но байты остаются в сокете.
- Затем потребляется ровно `headerSize` байт.
- При склейке заголовка с ClientHello/CONNECT в одном сегменте байты приложения не теряются.

**Блокер 3 — блокирующий вызов в accept-потоке:**
- `read()` принимает таймаут (`std::chrono::milliseconds`, по умолчанию 0 = forever).
- XMQ передаёт 3000ms (спека рекомендует ≥3s).
- Молчащий клиент больше не вешает accept-цикл — бросается `TimeoutException`.

### Дополнительные исправления (пункты 4–10)

4. **Проверка версии раньше проверки неполного префикса:**
   - Проверка срабатывает только когда буфер содержит ≥ max(5, 12) байт.
   - До этого короткий буфер сразу бросал исключение, хотя `read()` построен на «дочитать и повторить».

5. **`useLocal()` не делал `ntohs` для портов:**
   - Добавлен `ntohs()` для `sin_port`.
   - Теперь возвращает host order, как `parseV1`/`parseV2`.

6. **"PROXY UNKNOWN" возвращал жёсткие 15:**
   - Теперь возвращает `lineEnd + 2` (длина строки с CRLF).
   -正确处理 хвостовых пробелов.

7. **AF_UNIX: лимит 215 байт — не предел протокола:**
   - В спецификации: 16 + до 65535 (поле `len` — uint16).
   - Документация обновлена: 215 — лимит этого класса (адресные блоки + TLV, которые принимает эта версия).

8. **`MaxV1LineLength = 107` не использовался:**
   - `findLineEnd()` теперь использует `V1MaximumLine = ProxyProtocol::MaxV1LineLength`.

9. **`reinterpret_cast<uint32_t*>` без выравнивания (UB):**
   - Заменено на `memcpy(&value, ptr, sizeof(value))` + `ntohl/ntohs`.
   - Добавлен `#include <cstring>`.

10. **`Version::None` по умолчанию — «угадай версию»:**
    - Версия теперь обязательный аргумент для `read()` и `parse()`.
    - Убран `= Version::None` из сигнатур.

## Критерии готовности

1. Слушатель с `proxy_protocol: v2` за реальным/фейковым прокси отдаёт `whitelist`-проверкам
   и логам IP устройства, а не балансировщика.
2. MQTT-хендшейк (в т.ч. TLS) начинается после consumption заголовка; заголовок не попадает
   в поток MQTT.
3. Значение по умолчанию `none` — поведение без заголовков не меняется ни на один байт.
4. Все unit-тесты парсера проходят, включая hostile-входы; `--check-config` ругается на
   невалидное значение.

## Риски

- `FastTCPServer`/SPTK: если чтение заголовка требует доработки SPTK-уровня — это отдельный
  коммит в `~/workspace/sptk5/code`, не смешивать.
- TLS-порядок: SSL-слушатель может стартовать handshake изнутри accept-цикла SPTK —
  проверить `SSLServerConnection`/`Server::createConnectionSocket()` до начала работ.

## Документация (обновлено)

### Изменения в репозиториях

**`~/workspace/xmq_public`:**
- `CHANGELOG.md`: добавлен раздел `### Added` и `### Changed` для версии 1.2.2 с описанием
  всех исправлений после code review.
- `gui-react/src/help/ParameterHelp.js`: добавлено упоминание таймаута в 3 секунды для
  ожидания PROXY-заголовка.
- `tasks/proxy-protocol.md`: добавлен раздел "Статус реализации" с полным перечнем
  исправлений блокеров 1–3 и пунктов 4–10.

**`~/workspace/sptk5/code`:**
- `sptk5/net/ProxyProtocol.h`: обновлена документация класса — уточнено, что лимит 215 байт
  для v2 является ограничением этой реализации (адресные блоки и TLV, которые она принимает),
  а не пределом протокола (который 65535).

**`~/workspace/xmq_web_site`:**
- Требуется добавить страницу документации для PROXY protocol (аналогично
  `LoadBalancerDocumentation.jsx`). Пока страница не создана — это отдельная задача.

### Проверка

- Все unit-тесты SPTK проходят (795/795, 2 skip — не связаны с PROXY).
- XMQ собирается без ошибок, бинарник работает.
- Живой тест на thinker10 подтвердил: валидный заголовок → CONNACK 0, усечённый/дублирующий/
  чужой заголовок → отказ с логином.