# Конфигурация server и lifecycle

Каждый локальный server создаётся через `cHTTPX_AppServer()` и получает `chttpx_config_t`.

## Базовый config

```c
chttpx_config_t config = cHTTPX_DefaultConfig();
config.port = 8080;

chttpx_serv_t* server =
    cHTTPX_AppServer(&app, "main", &config);
```

Основные defaults:

| Поле | Default |
| --- | ---: |
| `port` | 8080 |
| `network_mode` | `cHTTPX_NETWORK_DUAL` |
| `max_clients` | 255 |
| `read_timeout_sec` | 30 |
| `write_timeout_sec` | 30 |
| `idle_timeout_sec` | 60 |
| `max_body_size` | 10 MiB |
| `max_upload_size` | 500 MiB |
| `max_header_size` | 16383 bytes |
| `request_id_enabled` | true |
| `metrics_enabled` | false |
| `default_language` | `"en"` |
| `log_level` | `cHTTPX_LOG_INFO` |

## Сетевой режим

По умолчанию server работает в dual-stack режиме. Один IPv6 listener, привязанный к `::`, принимает как обычные IPv6 connections, так и IPv4 connections через IPv4-mapped IPv6 addresses.

```c
chttpx_config_t config = cHTTPX_DefaultConfig();

/* Default: IPv4 + IPv6. */
config.network_mode = cHTTPX_NETWORK_DUAL;

/* Только IPv4. */
// config.network_mode = cHTTPX_NETWORK_IPV4;

/* Только IPv6. */
// config.network_mode = cHTTPX_NETWORK_IPV6;
```

При `cHTTPX_NETWORK_DUAL` один server доступен и через `http://127.0.0.1:8080`, и через `http://[::1]:8080`. IPv4-mapped адреса нормализуются перед записью в `req->client_ip`, поэтому IPv4 client будет иметь адрес `127.0.0.1`, а не `::ffff:127.0.0.1`.

Для локальных вызовов между сервисами задайте `cHTTPX_NETWORK_INTERNAL`. Сервер доступен через `cHTTPX_Call` и `cHTTPX_CallEx`, не открывает TCP-порт и не создаёт сетевой пул потоков. Для сетевого сервера можно явно указать числовой адрес IPv4 или IPv6. Несовместимый адрес, а также попытка задать адрес или TLS для внутреннего сервера приводят к ошибке создания.

```c
chttpx_config_t local = cHTTPX_DefaultConfig();
local.network_mode = cHTTPX_NETWORK_INTERNAL;
chttpx_serv_t* jobs = cHTTPX_AppServer(&app, "jobs", &local);

chttpx_config_t admin = cHTTPX_DefaultConfig();
admin.port = 9090;
chttpx_serv_t* dashboard = cHTTPX_AppServerBind(&app, "admin", &admin, "127.0.0.1");
```

## Собственные лимиты

```c
config.max_clients = 512;
config.max_header_size = 32 * 1024;
config.max_body_size = 4 * 1024 * 1024;
config.max_upload_size = 100ULL * 1024 * 1024;
config.read_timeout_sec = 20;
config.write_timeout_sec = 20;
```

Превышение body/upload limit обычно приводит к `413 Payload Too Large`, header limit — к `431 Request Header Fields Too Large`.

## Встроенные metrics

По умолчанию metrics выключены. Включаются до создания server:

```c
chttpx_config_t config = cHTTPX_DefaultConfig();
config.metrics_enabled = true;

chttpx_serv_t *server =
    cHTTPX_AppServer(&app, "main", &config);
```

Snapshot API и Prometheus endpoint описаны в [Metrics и Prometheus](../metrics/README_RU.md).

## Ошибки

Основные `chttpx_error_t`:

| Код | Значение |
| --- | --- |
| `cHTTPX_OK` | успех |
| `cHTTPX_ERR_MEMORY` | allocation failure |
| `cHTTPX_ERR_SOCKET` | socket error |
| `cHTTPX_ERR_BIND` | bind failed |
| `cHTTPX_ERR_LISTEN` | listen failed |
| `cHTTPX_ERR_INVALID_ARGUMENT` | неверные аргументы |
| `cHTTPX_ERR_LIMIT` | превышен limit |
| `cHTTPX_ERR_IO` | I/O error |
| `cHTTPX_ERR_NOT_FOUND` | target/resource не найден |
| `cHTTPX_ERR_PROTOCOL` | protocol error |
| `cHTTPX_ERR_STATE` | неверное состояние lifecycle |
| `cHTTPX_ERR_UNAVAILABLE` | remote server недоступен |
| `cHTTPX_ERR_TIMEOUT` | remote Call timeout |

`cHTTPX_AppServer()` возвращает pointer или `NULL`. Библиотека не вызывает `exit()` при обычной ошибке инициализации.

## Lifecycle

```c
chttpx_app_t app;

if (cHTTPX_AppInit(&app) != cHTTPX_OK)
    return 1;

chttpx_config_t config = cHTTPX_DefaultConfig();
config.port = 8080;

chttpx_serv_t* server =
    cHTTPX_AppServer(&app, "main", &config);

/* routes / middleware / CORS / logger */

int result = cHTTPX_AppRun(&app);

cHTTPX_AppShutdown(&app);
```

## Graceful shutdown

`cHTTPX_AppShutdown()` прекращает accept, закрывает listeners, ждёт активные requests, освобождает routes, CORS, middleware state, server objects и remote registrations.

## Event-driven runtime и worker pool

Цикл событий читает данные HTTP/2 и передаёт их в пул из 32 потоков. Рабочий поток разбирает данные, вызывает обработчики и формирует кадры ответа. Если сессия готова к чтению следующего запроса, поток сразу делает одну неблокирующую попытку отправить готовые кадры. Цикл событий дописывает остаток и следит за готовностью сокета. Пока клиент не передаёт данные или сокет не готов к записи, рабочий поток свободен. С каждой HTTP/2-сессией в один момент работает только один поток.

Синхронный обработчик, в том числе длительная отправка SSE, занимает рабочий поток до возврата. Лимит `max_clients` ограничивает число соединений.

## Thread safety

Routes/middleware настраивайте до `AppStart/AppRun`. Во время работы они должны рассматриваться как read-only.

Один request и его allocator должны использоваться одним worker thread. Shared state приложения синхронизируется самим приложением.

## HTTP model

Без TLS сервер различает HTTP/1.1 и HTTP/2 с предварительным знанием протокола (h2c). При TLS HTTP/2 согласуется через ALPN.

### Постоянные соединения HTTP/1.1

По умолчанию клиент может отправить до 1 000 запросов на одном соединении, в том числе через TLS. Сервер обрабатывает запросы по порядку и сохраняет байты следующего запроса, если они уже пришли. Для ответа с телом клиент должен прочитать указанное в `Content-Length` число байтов. Ожидание закрытия сокета после каждого ответа приведёт к задержке.

Чтобы завершить соединение после ответа, отправьте `Connection: close` в запросе или добавьте этот заголовок через `cHTTPX_HeaderAdd(res, "Connection", "close")` в обработчике. Сервер сам формирует заголовки длины и соединения. При ошибке разбора запроса, достижении лимита или остановке сервера соединение закрывается.

Простаивающее соединение занимает одно место в `max_clients`. При ожидании следующего запроса действует меньший из ненулевых таймаутов `read_timeout_sec` и `idle_timeout_sec`. Время ожидания сокета отслеживает колесо таймеров. Рабочий поток в это время свободен.
