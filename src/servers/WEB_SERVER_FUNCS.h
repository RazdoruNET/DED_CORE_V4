// WEB_SERVER_FUNCS.h - Web server function declarations
// This file should be included only once in the main compilation unit

#include "WEB_SERVER_VARS.h"
#include "DEVICE_API_ROUTES.h"
#include "core/net/MODULE_PAIRING.h"
#include "core/net/UPDATE_SERVER.h"
#include "core/migration/MIGRATION_SERVER.h"
#include "core/migration/MIGRATION_WIZARD.h"
#include "core/net/TLS_HTTP_ROUTES.h"

void initServerRoutes() {
#ifdef DED_CORE_LEGACY_LAYOUT
  // Прошивка перехода: файловая система ещё заводская, интерфейса V4 в ней нет,
  // а пройти настройку (домашняя сеть, ключ устройства, разрешение) человеку нужно
  // сразу после перепрошивки. Поэтому корень отдаёт визард из самого образа.
  registerMigrationWizardRoute(server);
#endif

  // В сборке V4 корень не регистрируется здесь: его отдаёт раздача статики
  // (registerStaticFiles), то есть настоящий интерфейс из LittleFS. Раньше здесь
  // возвращался номер версии текстом, и по адресу блока нельзя было открыть сам блок.

  // /reinit убран: он выставлял INIT_SYSTEM, который никто не читает, и не
  // перезагружал блок. Перезагрузка — GET /core/reboot.
}

// Материал TLS лежит в том же разделе, что и вшитый фронт, поэтому раздача статики
// обязана его не отдавать: /key.pem — приватный ключ устройства, и с ним можно выдать
// себя за блок перед приложением.
//
// Обработчики регистрируются ДО раздачи статики: ESPAsyncWebServer перебирает их в
// порядке регистрации, и первый совпавший забирает запрос. Иначе wildcard-статика
// отдала бы файл как обычный — ровно так ключ и утекал.
void registerPrivateFsGuards() {
  static const char *privatePaths[] = {"/key.pem", "/cert.pem"};

  for (const char *path : privatePaths) {
    server.on(path, HTTP_GET, [] (AsyncWebServerRequest *request) {
      request->send(404, "text/plain", "Not found");
    });
    server.on(path, HTTP_POST, [] (AsyncWebServerRequest *request) {
      request->send(404, "text/plain", "Not found");
    });
  }
}

void initRecoveryServerRoutes() {
  // Recovery server routes
}


// Вшитый фронт лежит в файловой системе двумя копиями: обычной и .gz. Сжатая нужна
// потому, что 273 КБ JS через TLS занимают сессию на три секунды, а каждая сессия —
// это память рядом с Bluetooth. Браузеры, которые открывают PWA, gzip понимают всегда;
// обычная копия остаётся для curl и диагностики.
static const char *staticMimeType(const String &path) {
  if (path.endsWith(".html")) return "text/html";
  if (path.endsWith(".js")) return "application/javascript";
  if (path.endsWith(".css")) return "text/css";
  if (path.endsWith(".json")) return "application/json";
  if (path.endsWith(".ico")) return "image/x-icon";
  if (path.endsWith(".txt")) return "text/plain";
  if (path.endsWith(".svg")) return "image/svg+xml";
  if (path.endsWith(".png")) return "image/png";
  return "application/octet-stream";
}

static bool clientAcceptsGzip(AsyncWebServerRequest *request) {
  if (!request->hasHeader("Accept-Encoding")) {
    return false;
  }

  return request->header("Accept-Encoding").indexOf("gzip") >= 0;
}

#ifndef DED_CORE_LEGACY_LAYOUT
// Фронт может быть ещё не залит: блок только что перешёл на новую разметку, а файловая
// система у него пустая. Пустой экран или «Not found» в этот момент выглядят как поломка,
// поэтому корень объясняет, что произошло и где взять интерфейс.
static const char DED_CORE_NO_INTERFACE_PAGE[] PROGMEM = R"HTML(<!doctype html>
<html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DED CORE — интерфейс не залит</title>
<style>body{font-family:system-ui,sans-serif;background:#111;color:#eee;margin:0;padding:24px;line-height:1.5}
h1{font-size:19px;margin:0 0 10px}a{color:#ff8a7a}code{color:#9ad}</style></head>
<body>
<h1>Интерфейс ещё не залит</h1>
<p>Блок работает, но встроенный интерфейс в файловую систему не загружен — так бывает
сразу после перехода на новую разметку флеша.</p>
<p>Откройте <a href="/update">страницу обновления</a> и загрузите образ файловой системы
кнопкой «Обновить файловую систему». Нужен ключ устройства, если блок уже привязан.</p>
<p>Версия прошивки: <code>%VERSION%</code></p>
</body></html>)HTML";

// Подстановка версии в PROGMEM-страницу: AsyncWebServer умеет процессор шаблона,
// поэтому версия не дублируется в двух местах.
String dedCoreNoInterfacePageProcessor(const String &var) {
  if (var == "VERSION") {
    return String(FIRMWARE_VERSION);
  }

  return String();
}
#endif

// Статика регистрируется ПОСЛЕДНЕЙ: обработчики API должны получать свои адреса
// раньше, а этот забирает всё остальное. Приватные файлы отсекаются раньше — см.
// registerPrivateFsGuards.
void registerStaticFiles(AsyncWebServer &srv) {
#ifndef DED_CORE_LEGACY_LAYOUT
  // Корень — сам вшитый интерфейс. Отдельный обработчик нужен потому, что общий wildcard
  // регистрируется по маске /*, а у "/" до него доходило не всегда: браузер по адресу
  // блока получал номер версии текстом вместо приложения.
  srv.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!DEVICE_FS.exists("/index.html")) {
      request->send_P(200, "text/html", DED_CORE_NO_INTERFACE_PAGE,
                      dedCoreNoInterfacePageProcessor);
      return;
    }

    String file = clientAcceptsGzip(request) && DEVICE_FS.exists("/index.html.gz")
        ? "/index.html.gz"
        : "/index.html";

    AsyncWebServerResponse *response = request->beginResponse(DEVICE_FS, file, "text/html");

    if (response == nullptr) {
      request->send(500, "text/plain", "Response failed");
      return;
    }

    if (file != "/index.html") {
      response->addHeader("Content-Encoding", "gzip");
    }

    response->addHeader("Cache-Control", "no-store");
    request->send(response);
  });
#endif

  srv.on("/*", HTTP_GET, [] (AsyncWebServerRequest *request) {
    String path = request->url();

    if (path == "/" || path.length() == 0) {
      path = "/index.html";
    }

    if (path.indexOf("..") >= 0) {
      request->send(400, "text/plain", "Bad path");
      return;
    }

    String file = path;

    if (clientAcceptsGzip(request) && DEVICE_FS.exists(path + ".gz")) {
      file = path + ".gz";
    }

    if (!DEVICE_FS.exists(file)) {
      request->send(404, "text/plain", "Not found");
      return;
    }

    AsyncWebServerResponse *response =
        request->beginResponse(DEVICE_FS, file, staticMimeType(path));

    if (response == nullptr) {
      request->send(500, "text/plain", "Response failed");
      return;
    }

    if (file != path) {
      response->addHeader("Content-Encoding", "gzip");
    }

    // no-store: после заливки новой файловой системы браузер не должен открывать
    // index.html из кеша — иначе он попросит уже удалённый main.js и экран останется чёрным.
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
  });
}

void initServer() {
  delay(500);

  if (!initFileSystem()) {
    return;
  }

  registerPrivateFsGuards();

  initServerRoutes();
  initRecoveryServerRoutes();
  registerDeviceApiRoutes(&server);
  registerModulePairingRoutes(&server);
  registerUpdateRoutes(&server);
  registerMigrationRoutes(&server);
  registerTlsHttpRoutes(&server);

  // Последней: всё, что не забрали API-маршруты выше, отдаётся из файловой системы.
  registerStaticFiles(server);

  server.begin();
}

void initRecoveryServer() {
  delay(500);

  if (!initFileSystem()) {
    return;
  }

  registerPrivateFsGuards();

  initRecoveryServerRoutes();
  registerStaticFiles(server);

  server.begin();
}

// Обычные серверы (HTTP 80 и WebSocket 81) на время HTTPS останавливаются: их сокеты
// и буферы — это та память, которой не хватает TLS-рукопожатию рядом с Bluetooth.
static bool plainWebServersRunning = true;

void stopPlainWebServers() {
  if (!plainWebServersRunning) {
    return;
  }

  webSocket.close();
  server.end();
  plainWebServersRunning = false;
  Serial.printf("TLS: plain HTTP/WS stopped, free=%u maxAlloc=%u\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}

void startPlainWebServers() {
  if (plainWebServersRunning) {
    return;
  }

  server.begin();
  webSocket.begin();
  plainWebServersRunning = true;
  Serial.printf("TLS: plain HTTP/WS started, free=%u maxAlloc=%u\n", ESP.getFreeHeap(), ESP.getMaxAllocHeap());
}

// Обёртки для HTTPS-сервера (core/net/TLS_SERVER.cpp): он живёт в отдельной единице
// трансляции и не может включать MODULE_PAIRING.h из-за несовместимых HTTP_*.
void dedModuleForget() {
  module_pairing::forgetModules();
}

String dedModulePairStart() {
  module_pairing::requestOpen();
  return module_pairing::stateJson();
}

String dedModulePairStop() {
  module_pairing::requestClose();
  return module_pairing::stateJson();
}
