#ifndef MIGRATION_SERVER_H
#define MIGRATION_SERVER_H

// Запуск перехода на новую разметку флеша по команде приложения.
//
// Устройство само скачивает полный образ с нашего сервиса (у него есть домашняя сеть),
// укладывает его в будущий слот app1, записывает новую таблицу партиций и перезагружается.
// Передавать 1.4 МБ через телефон не нужно — приложение только даёт команду и следит
// за ходом через /api/migration.
//
// Запись во флеш на короткое время останавливает оба ядра (кэш команд выключается),
// поэтому и обновление, и смена разметки разрешены только на заглушённом двигателе:
// на оборотах такие паузы могли бы сбить зажигание.

#include <Arduino.h>
#include <esp_system.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ESPAsyncWebServer.h>
#include "config/PROPS.h"
#include "core/ota/HYBRID_OTA.h"
#include "core/migration/PARTITION_MIGRATION.h"
#include "core/net/SERVICE_CLIENT.h"
#include "servers/WIFI_SERVER.h"

extern HybridOTAManager otaManager;

#define MIGRATION_CHUNK 2048

static TaskHandle_t migrationTaskHandle = nullptr;
static volatile bool migrationRunning = false;
static volatile uint8_t migrationProgress = 0;
static String migrationError;
static String migrationStep;

// Погашение одноразового кода мастера: пока идёт обращение к сервису, остальные
// операции с флешем и проверка обновлений ждут, чтобы не тратить память на второй TLS.
static volatile bool migrationRedeemRunning = false;
static volatile bool migrationCodeAccepted = false;
static String migrationCodeError;
static String pendingMigrationCode;

// Проверка подключения к интернету из визарда: тот же путь, что у перехода, но без
// кода и перепрошивки — подключаемся к домашней сети, сверяем часы и стучимся в сервис.
static volatile bool netCheckRunning = false;
static volatile bool netCheckOk = false;
static String netCheckStage;
static String netCheckError;

bool migrationInProgress() {
  return migrationRunning || migrationRedeemRunning || netCheckRunning;
}

// Код уже принят, и переход вот-вот начнётся: фоновой проверке обновлений в это
// время нельзя поднимать своё TLS-соединение — оно отнимет память у загрузки образа.
bool migrationFlowActive() {
  return migrationInProgress() || migrationCodeAccepted;
}

// Понятная причина, по которой не вышло подключиться к домашней сети.
String wifiConnectFailureText() {
  if (WIFI_UPDATE_STATUS == "network_not_found") {
    return "сеть не найдена рядом с блоком (нужна сеть 2,4 ГГц)";
  }

  if (WIFI_UPDATE_STATUS == "connect_failed") {
    return "сеть отклонила подключение — проверьте пароль";
  }

  return "сеть не ответила за 15 секунд";
}

// Текст транспортной ошибки HTTPClient (отрицательный код: не соединился, таймаут TLS).
String httpTransportErrorText(int code) {
  String text = HTTPClient::errorToString(code);

  if (text.length() == 0) {
    text = String(code);
  }

  return text;
}

// «Двигатель заглушён» — тот же порог, что у кнопок обновления и визарда (RPM > 100).
// Ноль требовал строгого равенства, а на заглушённом моторе датчик даёт единичные
// импульсы (шум, наводки), и переход молча не запускался: RPM = 1..100 считался
// работающим двигателем, хотя интерфейс разрешал нажать «Обновиться».
bool engineIsStopped() {
  return RPM <= 100;
}

// Последний выполненный шаг перехода храним в NVS. Если блок перезагрузится
// посреди загрузки, на следующем запросе образа видно, на каком шаге он упал:
// значение уходит параметром stage= в журнал сервиса (и в лог ниже).
static String migrationLastStage;

static void setMigrationStage(const char *stage) {
  if (migrationLastStage == stage) {
    return;
  }

  migrationLastStage = stage;
  preferences.putString("mig_stage", migrationLastStage);
  Serial.print("Migration: stage ");
  Serial.println(migrationLastStage);
}

// Скачиваем образ и укладываем его в будущий слот. Ничего не переключаем —
// переключение делает отдельный шаг (writePartitionTable + перезагрузка).
void migrationDownloadAndStage(const String &url, const String &expectedMd5,
                              const String &expectedSha256, size_t expectedSize) {
  WiFiClientSecure client;

  if (!serviceClientSetup(client)) {
    migrationError = "нет часов для проверки сертификата сервиса";
    return;
  }

  HTTPClient http;

  // Адрес от сервиса приводим к нашему HTTPS-адресу: за прокси в нём может быть
  // http:// или внутренний хост. Чужой адрес не принимаем.
  String downloadUrl = serviceAbsoluteUrl(url);

  if (downloadUrl.length() == 0) {
    migrationError = "сервис вернул недопустимый адрес прошивки";
    return;
  }

  // Диагностика перехода остаётся в журнале шлюза (лишние параметры API игнорирует):
  // шаг, на котором блок остановился в прошлый раз, причина его перезагрузки и запас
  // кучи. По ним видно, падает ли блок от паники, сторожа или нехватки памяти.
  String previousStage = preferences.getString("mig_stage", "");
  downloadUrl += downloadUrl.indexOf('?') >= 0 ? '&' : '?';

  if (previousStage.length() > 0) {
    downloadUrl += "stage=" + previousStage + "&";
  }

  downloadUrl += "reset=" + String((int)esp_reset_reason());
  downloadUrl += "&heap=" + String(ESP.getFreeHeap()) + "-" + String(ESP.getMaxAllocHeap());

  setMigrationStage("get");

  migrationStep = "Проверяем наличие прошивки";
  Serial.print("Migration: downloading ");
  Serial.println(downloadUrl);

  if (!http.begin(client, downloadUrl)) {
    migrationError = "не удалось начать загрузку";
    return;
  }

  String deviceKey = otaManager.getDeviceKey();
  if (deviceKey.length() > 0) {
    http.addHeader("X-Device-Key", deviceKey);
  }

  http.setTimeout(30000);
  unsigned long getStartedAt = millis();
  int code = http.GET();

  if (code <= 0) {
    char sslError[128] = {0};
    client.lastError(sslError, sizeof(sslError));
    Serial.printf("Migration: GET failed in %lu ms, code=%d, tls=%s, heap=%u/%u\n",
                  millis() - getStartedAt, code, sslError,
                  ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    migrationError = "сервис недоступен при загрузке: " + httpTransportErrorText(code) +
                     " (код " + String(code) + ")";
    http.end();
    return;
  }

  Serial.printf("Migration: GET ok in %lu ms, code=%d, size=%d\n",
                millis() - getStartedAt, code, http.getSize());

  if (code != HTTP_CODE_OK) {
    migrationError = "сервис не отдал прошивку (код " + String(code) + ")";
    http.end();
    return;
  }

  setMigrationStage("got200");

  int contentLength = http.getSize();
  size_t total = contentLength > 0 ? (size_t)contentLength : expectedSize;

  if (total == 0) {
    migrationError = "неизвестный размер прошивки";
    http.end();
    return;
  }

  setMigrationStage("erase");
  migrationStep = "Готовим слот";
  if (!stageBegin(total, migrationError)) {
    http.end();
    return;
  }

  setMigrationStage("download");
  migrationStep = "Загружаем прошивку";
  WiFiClient *stream = http.getStreamPtr();
  // Буфер в статике, а не на стеке задачи: его 2 КБ резервировались в кадре
  // вместе с TLS-рукопожатием и приближали переполнение стека.
  static uint8_t buffer[MIGRATION_CHUNK];
  size_t written = 0;

  while (http.connected() && written < total) {
    // Появление оборотов — немедленно прекращаем: зажигание важнее обновления.
    if (!engineIsStopped()) {
      migrationError = "двигатель запущен — обновление отменено";
      http.end();
      return;
    }

    size_t available = stream->available();
    if (available == 0) {
      delay(5);
      continue;
    }

    size_t want = available > sizeof(buffer) ? sizeof(buffer) : available;
    int read = stream->readBytes(buffer, want);

    if (read <= 0) {
      continue;
    }

    if (!stageWrite(buffer, read)) {
      migrationError = "ошибка записи во флеш";
      http.end();
      return;
    }

    written += read;
    migrationProgress = (uint8_t)((written * 100) / total);
  }

  http.end();

  setMigrationStage("verify");
  migrationStep = "Проверяем образ";
  if (!stageFinish(expectedMd5, expectedSha256, migrationError)) {
    return;
  }

  setMigrationStage("table");
  migrationStep = "Записываем новую разметку";
  if (!writePartitionTable(migrationError)) {
    return;
  }

  setMigrationStage("reboot");
  migrationStep = "Перезагружаемся";
  Serial.println("Migration: rebooting to apply the new layout");
  delay(500);
  ESP.restart();
}

void migrationTask(void *parameter) {
  String *target = (String *)parameter;
  String url = target[0];
  String expectedMd5 = target[1];
  String expectedSha256 = target[2];
  size_t expectedSize = (size_t)target[3].toInt();
  delete[] target;

  // Сторожевые таймеры не снимаем: после долгой операции их повторное включение
  // оставляло таймер просроченным, и блок падал с task_wdt уже после ошибки загрузки.
  // Вместо этого стирание слота идёт короткими блоками с паузой (PARTITION_MIGRATION.h),
  // а сетевые ожидания сами уступают процессор IDLE-задачам.
  migrationDownloadAndStage(url, expectedMd5, expectedSha256, expectedSize);

  // Сюда доходим только при ошибке: при успехе устройство уже перезагружается.
  Serial.print("Migration failed: ");
  Serial.println(migrationError);
  migrationRunning = false;
  migrationTaskHandle = nullptr;
  vTaskDelete(NULL);
}

bool startMigration(const String &url, const String &md5, const String &sha256, size_t size, String &error) {
  if (migrationInProgress()) {
    error = "переход уже выполняется";
    return false;
  }

  if (!partitionMigrationNeeded()) {
    error = "разметка уже новая";
    return false;
  }

  if (!engineIsStopped()) {
    error = "двигатель запущен — переходить на новую разметку нельзя";
    return false;
  }

  migrationError = "";
  migrationProgress = 0;
  migrationStep = "Начинаем";
  migrationRunning = true;

  String *argument = new String[4];
  argument[0] = url;
  argument[1] = md5;
  argument[2] = sha256;
  argument[3] = String((unsigned long)size);

  // Стеку с запасом: TLS с проверкой цепочки сертификатов и HTTPClient в задаче
  // перехода плюс буфер чтения образа — 24 КБ оказалось в притык, даём 32 КБ.
  if (xTaskCreatePinnedToCore(migrationTask, "migration", 32768, argument, 1,
                              &migrationTaskHandle, 1) != pdPASS) {
    delete[] argument;
    migrationRunning = false;
    error = "не удалось запустить задачу";
    return false;
  }

  return true;
}

// Автоматический переход: сервис сообщает о необходимости перехода в ответе на
// обычную проверку обновлений, и устройство выполняет его само.
//
// Так сделано намеренно: приложение открыто по HTTPS, а устройство отвечает по HTTP —
// браузер запретил бы приложению обратиться к блоку напрямую (mixed content).
// Устройство же само ходит в сервис и получает и разрешение, и адрес образа.
static unsigned long migrationStartAttemptAt = 0;

void resetMigrationStartThrottle() {
  migrationStartAttemptAt = 0;
}

void maybeStartMigrationFromService() {
  static unsigned long wifiConnectedSince = 0;

  if (migrationInProgress() || !partitionMigrationNeeded()) {
    return;
  }

  // Обычное обновление тоже пишет во флеш — одновременно нельзя.
  if (otaManager.isUpdating()) {
    return;
  }

  // Переход — операция с записью во флеш; после неудачной попытки пробуем снова
  // не сразу, а через полминуты.
  if (migrationStartAttemptAt != 0 && millis() - migrationStartAttemptAt < 30000) {
    return;
  }

  FirmwareInfo info = otaManager.getLastFirmwareInfo();

  if (!info.migrationRequired || info.migrationUrl.length() == 0) {
    return;
  }

  // Человек видит на странице, чего именно ждёт переход, а не пустой прогресс.
  // Сравниваем строку, чтобы не переписывать её каждые 2 мс (функция зовётся из цикла).
  if (!engineIsStopped()) {
    if (migrationStep != "Двигатель запущен — переход начнётся после остановки") {
      migrationStep = "Двигатель запущен — переход начнётся после остановки";
    }
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    wifiConnectedSince = 0;

    if (migrationStep != "Нет связи с домашней сетью — ждём подключения") {
      migrationStep = "Нет связи с домашней сетью — ждём подключения";
    }
    return;
  }

  if (wifiConnectedSince == 0) {
    wifiConnectedSince = millis();
  }

  // Сразу после старта точки доступа и переключения канала STA нужно несколько секунд,
  // чтобы сеть устоялась: иначе TLS-рукопожатие стартует поверх нестабильного канала
  // и обрывается с connection lost (-5).
  if (millis() - wifiConnectedSince < 5000) {
    if (migrationStep != "Ждём стабильного подключения к сети") {
      migrationStep = "Ждём стабильного подключения к сети";
    }
    return;
  }

  if (migrationStep != "Начинаем переход") {
    migrationStep = "Начинаем переход";
  }
  migrationStartAttemptAt = millis();

  String error;
  if (startMigration(info.migrationUrl, info.migrationMd5, info.migrationSha256, info.migrationSize, error)) {
    Serial.println("Migration: started on service request");
  } else {
    // Раньше причина оставалась только в Serial, а на странице навсегда застывало
    // «код принят — начинаем переход». Теперь она видна в интерфейсе.
    migrationError = error;
    migrationStep = "";
    Serial.print("Migration: not started: ");
    Serial.println(error);
  }
}

// Погашение одноразового кода мастера:
//   1. блок подключается к домашней сети (её владелец указал в визарде);
//   2. отправляет на сервис код и свой MAC по HTTPS;
//   3. получает ключ устройства, привязку к владельцу и правила перехода;
//   4. сохраняет ключ в NVS и правила в OTA-менеджере — дальше переход запускает
//      maybeStartMigrationFromService, как после обычного разрешения сервиса.
static void migrationRedeemFail(const String &message) {
  migrationCodeError = message;
  migrationStep = "";
  migrationRedeemRunning = false;
  Serial.print("Migration: code redemption failed: ");
  Serial.println(message);
}

void migrationRedeemTaskBody(const String &code) {
  // Ответ на POST /api/migration/redeem должен уйти в браузер до того, как блок
  // переключит точку доступа на канал домашней сети.
  vTaskDelay(500 / portTICK_PERIOD_MS);

  if (WIFI_UPDATE_SSID.length() == 0) {
    migrationRedeemFail("не указана домашняя сеть Wi-Fi");
    return;
  }

  if (WiFi.status() != WL_CONNECTED || WiFi.SSID() != WIFI_UPDATE_SSID) {
    migrationStep = "Подключаемся к домашней сети";
    WIFI_LAST_ATTEMPT_TIME = 0;
    connectToConfiguredWifi();
  }

  if (WiFi.status() != WL_CONNECTED) {
    migrationRedeemFail("не удалось подключиться к домашней сети: " + wifiConnectFailureText());
    return;
  }

  WiFiClientSecure client;

  if (!serviceClientSetup(client)) {
    migrationRedeemFail("не удалось сверить часы через интернет (NTP) — проверьте выход в интернет");
    return;
  }

  migrationStep = "Проверяем код мастера";

  String mac = WiFi.macAddress();
  mac.replace(":", "");
  mac.toLowerCase();

  String url = String(SERVICE_BASE_URL) + "/device/migration-code?mac=" + mac;
  uint32_t slotSize = currentApp0Size();

  if (slotSize > 0) {
    url += "&slot=" + String((unsigned long)slotSize);
  }

  url += "&type=Kernel";

  HTTPClient http;

  if (!http.begin(client, url)) {
    migrationRedeemFail("не удалось начать проверку кода");
    return;
  }

  http.addHeader("X-Migration-Code", code);
  http.setTimeout(OTA_TIMEOUT);

  // Задача работает на ядре 0: рукопожатие TLS не уступает процессор несколько секунд,
  // и без снятия сторожевого таймера блок перезагружался прямо посреди проверки кода.
  disableCore0WDT();
  int httpCode = http.GET();
  String payload = http.getString();
  enableCore0WDT();
  http.end();

  if (httpCode <= 0) {
    migrationRedeemFail("сервис недоступен: " + httpTransportErrorText(httpCode));
    return;
  }

  if (httpCode != HTTP_CODE_OK) {
    DynamicJsonBuffer errorBuffer;
    JsonObject &errorJson = errorBuffer.parseObject(payload);
    const char *serviceError = errorJson.success() ? errorJson["error"].as<const char *>() : nullptr;

    migrationRedeemFail(serviceError != nullptr
                            ? String(serviceError)
                            : ("сервис отклонил код (код " + String(httpCode) + ")"));
    return;
  }

  DynamicJsonBuffer jsonBuffer;
  JsonObject &root = jsonBuffer.parseObject(payload);

  if (!root.success()) {
    migrationRedeemFail("сервис вернул непонятный ответ");
    return;
  }

  const char *deviceKey = root["deviceKey"].as<const char *>();

  if (deviceKey != nullptr && strlen(deviceKey) >= 32) {
    otaManager.setDeviceKey(String(deviceKey));
    Serial.println("Migration: device key received and saved");
  }

  JsonObject &migration = root["migration"];

  if (!migration.success() || migration["required"] != true) {
    migrationRedeemFail("сервис не выдал правила перехода");
    return;
  }

  String downloadUrl = migration["downloadUrl"].as<String>();
  String md5 = migration["md5"].as<String>();
  String sha256 = migration["sha256"].as<String>();
  uint32_t size = migration["size"];

  if (downloadUrl.length() == 0 || size == 0) {
    migrationRedeemFail("сервис вернул неполные правила перехода");
    return;
  }

  otaManager.applyMigrationRules(downloadUrl, md5, sha256, size);
  migrationCodeAccepted = true;
  migrationStep = "Код принят — начинаем переход";
  resetMigrationStartThrottle();
  migrationRedeemRunning = false;
  Serial.println("Migration: code accepted, starting transition automatically");
}

void migrationRedeemJob() {
  String code = pendingMigrationCode;
  pendingMigrationCode = "";
  migrationRedeemTaskBody(code);
}

static void netCheckFail(const String &message) {
  netCheckError = message;
  netCheckStage = "";
  netCheckRunning = false;
  Serial.print("Migration: internet check failed: ");
  Serial.println(message);
}

// Проверка подключения к интернету из визарда: подключаемся к домашней сети,
// сверяем часы и убеждаемся, что сервис отвечает по HTTPS. Код мастера не нужен:
// запрос без него сервис отклоняет (400), но сам ответ доказывает, что сеть, DNS,
// часы и проверка сертификата работают.
void migrationNetCheckTaskBody() {
  // Ответ на POST /api/migration/check должен уйти в браузер до переключения канала.
  vTaskDelay(500 / portTICK_PERIOD_MS);

  if (WIFI_UPDATE_SSID.length() == 0) {
    netCheckFail("не указана домашняя сеть Wi-Fi");
    return;
  }

  if (WiFi.status() != WL_CONNECTED || WiFi.SSID() != WIFI_UPDATE_SSID) {
    netCheckStage = "Подключаемся к домашней сети";
    WIFI_LAST_ATTEMPT_TIME = 0;
    connectToConfiguredWifi();
  }

  if (WiFi.status() != WL_CONNECTED) {
    netCheckFail("не удалось подключиться к домашней сети: " + wifiConnectFailureText());
    return;
  }

  netCheckStage = "Сеть найдена, сверяем часы";

  WiFiClientSecure client;

  if (!serviceClientSetup(client)) {
    netCheckFail("не удалось сверить часы через интернет (NTP) — проверьте выход в интернет");
    return;
  }

  netCheckStage = "Проверяем связь с сервисом";

  HTTPClient http;
  String url = String(SERVICE_BASE_URL) + "/device/migration-code";

  if (!http.begin(client, url)) {
    netCheckFail("не удалось подготовить запрос к сервису");
    return;
  }

  http.setTimeout(OTA_TIMEOUT);

  disableCore0WDT();
  int httpCode = http.GET();
  enableCore0WDT();
  http.end();

  if (httpCode <= 0) {
    netCheckFail("сервис недоступен: " + httpTransportErrorText(httpCode));
    return;
  }

  // Без кода мастера сервис отвечает 400 — для проверки годится любой ответ,
  // кроме серверной ошибки: он доказывает, что HTTPS-соединение состоялось.
  if (httpCode >= 500) {
    netCheckFail("сервис ответил ошибкой (код " + String(httpCode) + ")");
    return;
  }

  netCheckStage = "сервис отвечает, интернет работает";
  netCheckOk = true;
  netCheckRunning = false;
  Serial.println("Migration: internet check passed");
}

void migrationNetCheckJob() {
  migrationNetCheckTaskBody();
}

void sendMigrationStatus(AsyncWebServerRequest *request) {
  StaticJsonBuffer<2048> jsonBuffer;
  JsonObject &json = jsonBuffer.createObject();

  json["needed"] = partitionMigrationNeeded();
  json["running"] = migrationRunning;
  json["progress"] = migrationProgress;
  json["step"] = migrationStep;
  json["error"] = migrationError;
  json["state"] = migrationState();
  json["appSlotSize"] = (uint32_t)currentApp0Size();
  json["newAppSlotSize"] = (uint32_t)NEW_APP0_SIZE;
  json["rpm"] = RPM;
  json["firmware"] = FIRMWARE_VERSION;
  // Переход невозможен без интернета: образ полной прошивки устройство скачивает само.
  json["wifiConnected"] = (WiFi.status() == WL_CONNECTED);
  json["wifiStatus"] = WIFI_UPDATE_STATUS;
  // Разрешение сервиса видно только в ответе на проверку обновлений: странице перехода
  // без этого поля пришлось бы угадывать, выполнено ли условие для кнопки «Начать переход».
  json["serviceAllowed"] = otaManager.getLastFirmwareInfo().migrationRequired;
  json["deviceKeySet"] = otaManager.getDeviceKey().length() > 0;
  json["redeeming"] = migrationRedeemRunning;
  json["codeAccepted"] = migrationCodeAccepted;
  json["codeError"] = migrationCodeError;
  json["netCheckRunning"] = netCheckRunning;
  json["netCheckOk"] = netCheckOk;
  json["netCheckStage"] = netCheckStage;
  json["netCheckError"] = netCheckError;

  String body = "";
  json.printTo(body);

  request->send(200, "application/json", body);
}

// Права как у обновления по воздуху: ключ устройства обязателен, если он выдан;
// из сети точки доступа — только пока блока ещё не привязали (иначе переход на новую
// разметку мог бы запустить любой, кто узнал пароль точки доступа).
// Определение — core/net/MODULE_PAIRING.h: модуль сопряжения подключается позже,
// поэтому объявляем проверку здесь.
bool devicePairingWindowOpen();

bool migrationRequestAllowed(AsyncWebServerRequest *request) {
  String deviceKey = otaManager.getDeviceKey();

  if (deviceKey.length() > 0) {
    if (!request->hasHeader("X-Device-Key")) {
      return false;
    }

    // Сравнение в постоянном времени — как в остальных проверках ключа.
    const String provided = request->getHeader("X-Device-Key")->value();

    if (provided.length() != deviceKey.length()) {
      return false;
    }

    unsigned char diff = 0;

    for (size_t i = 0; i < provided.length(); i++) {
      diff |= static_cast<unsigned char>(provided[i] ^ deviceKey[i]);
    }

    return diff == 0;
  }

  if (devicePairingWindowOpen()) {
    return false;
  }

  // См. DEVICE_API_ROUTES.h: подсеть клиента ничего не доказывает, сравниваем
  // локальный адрес соединения с адресом точки доступа.
  return request->client()->localIP() == WiFi.softAPIP();
}

// Код мастера сам доказывает право на переход, а сеть блока — локальный канал
// владельца: разрешаем запрос из точки доступа или по ключу устройства.
bool migrationRedeemAllowed(AsyncWebServerRequest *request) {
  if (otaManager.getDeviceKey().length() > 0 && dedCoreKeyMatches(request)) {
    return true;
  }

  return dedCoreFromAccessPoint(request);
}

void registerMigrationRoutes(AsyncWebServer *server) {
  server->on("/api/migration", HTTP_GET, [](AsyncWebServerRequest *request) {
    sendMigrationStatus(request);
  });

  // Визард перехода: владелец вводит домашний Wi-Fi и одноразовый код мастера,
  // нажимает «Обновиться» — дальше блок всё делает сам.
  server->on("/api/migration/redeem", HTTP_POST, [](AsyncWebServerRequest *request) {}, nullptr,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
      static String body;
      static bool denied;

      if (index == 0) {
        body = "";
        denied = total > 1024 || !migrationRedeemAllowed(request);

        if (denied) {
          request->send(403, "text/plain", "Нужен доступ из сети блока или ключ устройства");
          return;
        }

        body.reserve(total + 1);
      }

      if (denied) {
        return;
      }

      body.concat((const char *)data, len);

      if (index + len < total) {
        return;
      }

      DynamicJsonBuffer jsonBuffer;
      JsonObject &json = jsonBuffer.parseObject(body);
      body = "";

      if (!json.success()) {
        request->send(400, "text/plain", "Ожидается JSON с сетью и кодом");
        return;
      }

      String code = json["code"].as<String>();
      code.trim();

      if (code.length() < 6) {
        request->send(400, "text/plain", "Нужен одноразовый код от мастера");
        return;
      }

      String ssid = json["ssid"].as<String>();
      ssid.trim();
      String pass = json["pass"].as<String>();

      if (ssid.length() == 0 && WIFI_UPDATE_SSID.length() == 0) {
        request->send(400, "text/plain", "Укажите имя домашней сети Wi-Fi");
        return;
      }

      if (migrationInProgress() || otaManager.isUpdating()) {
        request->send(409, "text/plain", "Переход или обновление уже выполняется");
        return;
      }

      if (!partitionMigrationNeeded()) {
        request->send(409, "text/plain", "Разметка уже новая — переход не нужен");
        return;
      }

      // Флаг ставим до сохранения сети: фоновая задача обновлений проверяет его
      // и не должна начать своё подключение по только что записанным настройкам.
      pendingMigrationCode = code;
      migrationCodeError = "";
      migrationCodeAccepted = false;
      migrationError = "";
      resetMigrationStartThrottle();
      migrationRedeemRunning = true;
      migrationStep = "Проверяем код мастера";

      if (ssid.length() > 0) {
        WIFI_UPDATE_SSID = ssid;
        WIFI_UPDATE_PASSWORD = pass;
      }

      WIFI_AUTO_UPDATE_ENABLED = true;
      preferences.putString("wifi_ssid", WIFI_UPDATE_SSID);
      preferences.putString("wifi_pass", WIFI_UPDATE_PASSWORD);
      preferences.putBool("wifi_auto", true);

      if (!startDeviceJob(migrationRedeemJob, "TaskMigrationCode", DEVICE_JOB_STACK)) {
        migrationRedeemRunning = false;
        migrationStep = "";
        request->send(503, "text/plain", "Не хватает памяти на проверку кода");
        return;
      }

      request->send(202, "application/json", "{\"started\":true}");
    });

  // Кнопка «Проверить подключение»: тот же путь, что у перехода, но без кода
  // и перепрошивки — подключение к домашней сети, часы и ответ сервиса по HTTPS.
  server->on("/api/migration/check", HTTP_POST, [](AsyncWebServerRequest *request) {}, nullptr,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
      static String body;
      static bool denied;

      if (index == 0) {
        body = "";
        denied = total > 1024 || !migrationRedeemAllowed(request);

        if (denied) {
          request->send(403, "text/plain", "Нужен доступ из сети блока или ключ устройства");
          return;
        }

        body.reserve(total + 1);
      }

      if (denied) {
        return;
      }

      body.concat((const char *)data, len);

      if (index + len < total) {
        return;
      }

      DynamicJsonBuffer jsonBuffer;
      JsonObject &json = jsonBuffer.parseObject(body);
      body = "";

      if (!json.success()) {
        request->send(400, "text/plain", "Ожидается JSON с сетью Wi-Fi");
        return;
      }

      String ssid = json["ssid"].as<String>();
      ssid.trim();

      if (ssid.length() == 0) {
        request->send(400, "text/plain", "Укажите имя домашней сети Wi-Fi");
        return;
      }

      if (migrationInProgress() || otaManager.isUpdating()) {
        request->send(409, "text/plain", "Проверка, переход или обновление уже выполняются");
        return;
      }

      netCheckError = "";
      netCheckOk = false;
      netCheckStage = "Подключаемся к домашней сети";
      netCheckRunning = true;

      WIFI_UPDATE_SSID = ssid;
      WIFI_UPDATE_PASSWORD = json["pass"].as<String>();
      WIFI_AUTO_UPDATE_ENABLED = true;
      preferences.putString("wifi_ssid", WIFI_UPDATE_SSID);
      preferences.putString("wifi_pass", WIFI_UPDATE_PASSWORD);
      preferences.putBool("wifi_auto", true);

      if (!startDeviceJob(migrationNetCheckJob, "TaskNetCheck", DEVICE_JOB_STACK)) {
        netCheckRunning = false;
        netCheckStage = "";
        request->send(503, "text/plain", "Не хватает памяти на проверку подключения");
        return;
      }

      request->send(202, "application/json", "{\"started\":true}");
    });

  // Кнопка «Стереть данные подключения»: убирает сохранённые SSID и пароль
  // домашней сети и отключает станцию. Ключ устройства и правила перехода не трогаем.
  server->on("/api/migration/wifi/clear", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!migrationRedeemAllowed(request)) {
      request->send(403, "text/plain", "Нужен доступ из сети блока или ключ устройства");
      return;
    }

    if (migrationInProgress() || otaManager.isUpdating()) {
      request->send(409, "text/plain", "Проверка, переход или обновление уже выполняются");
      return;
    }

    WIFI_UPDATE_SSID = "";
    WIFI_UPDATE_PASSWORD = "";
    WIFI_AUTO_UPDATE_ENABLED = false;
    WIFI_LAST_ATTEMPT_TIME = 0;
    WIFI_UPDATE_STATUS = "idle";

    preferences.putString("wifi_ssid", "");
    preferences.putString("wifi_pass", "");
    preferences.putBool("wifi_auto", false);

    WiFi.disconnect(false);

    netCheckStage = "";
    netCheckError = "";
    netCheckOk = false;

    request->send(200, "application/json", "{\"cleared\":true}");
  });

  server->on("/api/migrate", HTTP_POST, [](AsyncWebServerRequest *request) {}, nullptr,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
      static String body;

      if (index == 0) {
        body = "";

        // Лимит и права проверяем до reserve: иначе объявленный в запросе размер
        // тела заставлял устройство выделять под него произвольный объём памяти.
        if (total > 1024 || !migrationRequestAllowed(request)) {
          request->send(403, "text/plain", "Нужен доступ из сети блока или ключ устройства");
          return;
        }

        body.reserve(total + 1);
      }

      if (!migrationRequestAllowed(request)) {
        return;
      }

      body.concat((const char *)data, len);

      if (index + len < total) {
        return;
      }

      StaticJsonBuffer<512> jsonBuffer;
      JsonObject &json = jsonBuffer.parseObject(body);
      body = "";

      if (!json.success() || json["confirm"] != true) {
        request->send(400, "text/plain", "Нужно подтверждение перехода");
        return;
      }

      // Адрес образа не берём из запроса: иначе блок можно было бы отправить на чужой
      // хост и вместе с запросом отдать ключ устройства. Берём только то, что разрешил
      // сервис, — устройство получает это при проверке обновлений.
      FirmwareInfo info = otaManager.getLastFirmwareInfo();

      if (!info.migrationRequired || info.migrationUrl.length() == 0) {
        request->send(409, "text/plain", "Сервис ещё не разрешил переход для этого блока");
        return;
      }

      String error;

      if (!startMigration(info.migrationUrl, info.migrationMd5, info.migrationSha256, info.migrationSize, error)) {
        request->send(409, "text/plain", error);
        return;
      }

      request->send(202, "text/plain", "Переход на новую разметку начат");
    });
}

#endif // MIGRATION_SERVER_H
