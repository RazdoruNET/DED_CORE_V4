#ifndef PARTITION_MIGRATION_H
#define PARTITION_MIGRATION_H

// Перевод устройства с заводской разметки флеша на разметку DED CORE V4.
//
// Зачем вообще менять разметку. Заводские устройства приходят со слотом приложения
// 1280 КБ (их собственная partitions.bin). Полная прошивка DED CORE V4 с TLS и Bluetooth
// занимает 1.41 МБ и в такой слот не помещается, а слот изменить обычным обновлением
// нельзя: библиотека Update пишет образ строго в существующий слот.
//
// Разметку приходится переписывать самим: она лежит в одном секторе по адресу 0x8000.
// Это единственный по-настоящему рискованный момент — если питание пропадёт ровно
// во время стирания сектора (десятки миллисекунд), загрузчик не найдёт таблицу и
// устройство придётся подключать по проводу. Всё остальное устроено так, чтобы
// прерывание ничего не ломало: пока таблица не записана, устройство грузит прежнюю
// прошивку, а новая сначала целиком укладывается в неактивный слот и проверяется.
//
// Порядок работы (между шагами устройство перезагружается):
//   1. Приложение DED CORE V4 (облегчённая сборка, она помещается в заводской слот)
//      скачивает и укладывает полный образ в будущий слот app1 (NEW_APP1_OFFSET).
//      В заводской таблице этот адрес занят файловой системой, поэтому настройки
//      владельца переносятся в NVS ДО этого шага (LEGACY_CONFIG_IMPORT.h).
//   2. Пишется новая таблица, читается обратно и сверяется. Не совпало — вернём старую.
//   3. Перезагрузка. Загрузчик работает по новой таблице, но грузит app0 — ту же
//      облегчённую прошивку с того же адреса 0x10000, поэтому всё продолжает работать.
//   4. Устройство убеждается, что уложенный образ похож на прошивку, и переключает
//      загрузку на app1 (esp_ota_set_boot_partition) и перезагружается.
//   5. Загружается полная прошивка. Если с ней что-то не так, загрузчик возвращается
//      на app0 — устройство остаётся рабочим и может повторить попытку.
//
// Состояние шагов хранится в NVS: между ними устройство выключают, а передумать
// должно быть так же безопасно, как продолжить.

#include <Arduino.h>
#include <Preferences.h>
#include <MD5Builder.h>
#include "core/net/IMAGE_HASH.h"
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_flash.h>
#include <esp32/rom/spi_flash.h>

extern "C" void spi_flash_disable_interrupts_caches_and_other_cpu(void);
extern "C" void spi_flash_enable_interrupts_caches_and_other_cpu(void);

extern Preferences preferences;

// Куда писать новую таблицу и что в ней должно быть (совпадает с partitions_ded_core.csv).
#define PARTITION_TABLE_ADDR     0x8000
#define PARTITION_TABLE_SECTOR   0x8000
// Записей в таблице — пять (nvs, otadata, app0, app1, spiffs), плюс отдельная
// запись с контрольной суммой. Формат совпадает с тем, что генерирует PlatformIO
// из partitions_ded_core.csv, иначе полная прошивка не найдёт свою файловую систему.
#define PARTITION_TABLE_ENTRIES  5
#define PARTITION_TABLE_SIZE     192

// Новая разметка: app-слоты по 1664 КБ, файловая система 704 КБ.
// Должно совпадать с partitions_ded_core.csv — сверить можно так:
//   python3 ~/.platformio/packages/framework-arduinoespressif32/tools/gen_esp32part.py partitions_ded_core.csv /tmp/ref.bin
#define NEW_APP0_OFFSET  0x010000
#define NEW_APP0_SIZE    0x1A0000
#define NEW_APP1_OFFSET  0x1B0000
#define NEW_APP1_SIZE    0x1A0000
// Раздел файловой системы. Метка остаётся "spiffs" не по ошибке: Arduino-ядро 2.x
// монтирует раздел именно по этой метке (LittleFS.begin() тоже ищет "spiffs"),
// а внутри уже лежит LittleFS — см. src/core/storage/DEVICE_FS.h.
#define NEW_SPIFFS_OFFSET 0x350000
#define NEW_SPIFFS_SIZE  0x0B0000

// Отметки шагов в NVS.
#define MIGRATION_STATE_KEY "mig_state"
#define MIGRATION_STATE_STAGED 1   // образ уложен и проверен, таблица ещё старая
#define MIGRATION_STATE_TABLE_WRITTEN 2 // таблица записана, ждём переключения на app1
#define MIGRATION_STATE_DONE 3     // переключение выполнено

#define MIGRATION_MAX_FIRMWARE (NEW_APP1_SIZE - 0x1000)

struct PartitionEntry {
  uint16_t magic;
  uint8_t type;
  uint8_t subtype;
  uint32_t offset;
  uint32_t size;
  uint8_t label[16];
  uint32_t flags;
} __attribute__((packed));

struct PartitionTableImage {
  PartitionEntry entries[PARTITION_TABLE_ENTRIES];
  // Запись с суммой: два байта 0xEB 0xEB, четырнадцать 0xFF, затем сама сумма.
  uint8_t md5Marker[16];
  uint8_t md5[16];
} __attribute__((packed));

PartitionEntry makePartitionEntry(uint8_t type, uint8_t subtype, uint32_t offset,
                                 uint32_t size, const char *label) {
  PartitionEntry entry = {};
  entry.magic = 0x50AA;
  entry.type = type;
  entry.subtype = subtype;
  entry.offset = offset;
  entry.size = size;
  entry.flags = 0;
  strncpy((char *)entry.label, label, sizeof(entry.label) - 1);
  return entry;
}

// Собирает образ таблицы партиций вместе с контрольной суммой, как её проверяет загрузчик.
void buildPartitionTable(PartitionTableImage &table) {
  table.entries[0] = makePartitionEntry(1, 2, 0x009000, 0x005000, "nvs");
  table.entries[1] = makePartitionEntry(1, 0, 0x00E000, 0x002000, "otadata");
  table.entries[2] = makePartitionEntry(0, 0x10, NEW_APP0_OFFSET, NEW_APP0_SIZE, "app0");
  table.entries[3] = makePartitionEntry(0, 0x11, NEW_APP1_OFFSET, NEW_APP1_SIZE, "app1");
  table.entries[4] = makePartitionEntry(1, 0x82, NEW_SPIFFS_OFFSET, NEW_SPIFFS_SIZE, "spiffs");

  memset(table.md5Marker, 0xFF, sizeof(table.md5Marker));
  table.md5Marker[0] = 0xEB;
  table.md5Marker[1] = 0xEB;

  MD5Builder md5;
  md5.begin();
  md5.add((uint8_t *)table.entries, sizeof(table.entries));
  md5.calculate();
  md5.getBytes(table.md5);
}

// Размер слота, по которому сейчас работает устройство. 0 — таблица не читается.
//
// Результат кешируется: таблица разделов меняется только перезаписью сектора и
// перезагрузкой, а функцию зовёт цикл задачи сервера каждые 2 мс. Каждый вызов
// esp_partition_find_first — это malloc, и при заполненной куче он возвращает NULL,
// после чего IDF падает внутри себя (StoreProhibited) — так блок уходил в
// перезагрузку сразу после старта HTTPS.
uint32_t currentApp0Size() {
  static uint32_t cachedSize = 0;
  static unsigned long lastTry = 0;

  if (cachedSize != 0) {
    return cachedSize;
  }

  // Таблица не читается — не долбим flash чаще раза в 5 секунд.
  if (lastTry != 0 && millis() - lastTry < 5000UL) {
    return 0;
  }
  lastTry = millis();

  const esp_partition_t *running = esp_partition_find_first(
      ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);

  if (running == nullptr) {
    return 0;
  }

  cachedSize = running->size;
  return cachedSize;
}

// Нужна ли миграция: устройство пришло с заводской разметкой.
bool partitionMigrationNeeded() {
  uint32_t size = currentApp0Size();

  if (size == 0) {
    return false;
  }

  return size != NEW_APP0_SIZE;
}

int migrationState() {
  return preferences.getInt(MIGRATION_STATE_KEY, 0);
}

void setMigrationState(int state) {
  preferences.putInt(MIGRATION_STATE_KEY, state);
}

// Проверка, что в буфере действительно прошивка ESP32, а не что попало.
bool looksLikeFirmware(const uint8_t *data, size_t len) {
  if (len < 8 || data[0] != 0xE9) {
    return false;
  }

  uint8_t segments = data[1];
  return segments > 0 && segments <= 16;
}

// --- Укладка образа в будущий слот app1 (пока таблица ещё заводская) ---

static size_t stageWritten = 0;
static size_t stageTotal = 0;
static bool stageActive = false;
static ImageHasher stageHasher;

bool stageBegin(size_t totalSize, String &error) {
  if (totalSize < 64 * 1024 || totalSize > MIGRATION_MAX_FIRMWARE) {
    error = "размер образа не подходит для нового слота";
    return false;
  }

  if (!partitionMigrationNeeded()) {
    error = "разметка уже новая";
    return false;
  }

  if (migrationState() == MIGRATION_STATE_DONE) {
    error = "переход уже выполнен";
    return false;
  }

  // Стираем ровно столько, сколько займёт образ, выровняв по секторам.
  size_t eraseSize = (totalSize + 0xFFF) & ~0xFFFUL;

  Serial.print("Migration: staging ");
  Serial.print(totalSize);
  Serial.println(" bytes to app1");

  // Стираем блоками, а не одним куском: драйвер флеша держит кэш выключенным на всё
  // время одного вызова, а стирание 1.5 МБ занимает секунды. На это время встают оба
  // ядра и сеть. Между блоками по 64 КБ успевают отработать задачи, сторожевые
  // таймеры и WiFi, поэтому блок не уходит в перезагрузку посреди стирания.
  const size_t eraseChunk = 0x10000;

  for (size_t offset = 0; offset < eraseSize; offset += eraseChunk) {
    size_t chunk = eraseSize - offset;
    if (chunk > eraseChunk) {
      chunk = eraseChunk;
    }

    if (esp_flash_erase_region(NULL, NEW_APP1_OFFSET + offset, chunk) != ESP_OK) {
      error = "не удалось очистить будущий слот";
      return false;
    }

    vTaskDelay(1);
  }

  stageWritten = 0;
  stageTotal = totalSize;
  stageActive = true;
  stageHasher.begin();
  return true;
}

bool stageWrite(const uint8_t *data, size_t len) {
  if (!stageActive || stageWritten + len > stageTotal) {
    return false;
  }

  if (esp_flash_write(NULL, data, NEW_APP1_OFFSET + stageWritten, len) != ESP_OK) {
    stageActive = false;
    return false;
  }

  stageHasher.add(data, len);
  stageWritten += len;
  return true;
}

// Сверяет уложенные байты с ожидаемой суммой от сервера и проверяет заголовок
// образа во флеше. Сумма обязательна: образ, который нельзя проверить, во флеш
// не переключаем.
bool stageFinish(const String &expectedMd5, const String &expectedSha256, String &error) {
  if (!stageActive || stageWritten != stageTotal) {
    error = "образ уложен не полностью";
    stageActive = false;
    return false;
  }

  if (!stageHasher.matches(expectedSha256, expectedMd5, error)) {
    stageActive = false;
    return false;
  }

  uint8_t header[8] = {};
  if (esp_flash_read(NULL, header, NEW_APP1_OFFSET, sizeof(header)) != ESP_OK ||
      !looksLikeFirmware(header, sizeof(header))) {
    error = "уложенный образ не похож на прошивку";
    stageActive = false;
    return false;
  }

  stageActive = false;
  setMigrationState(MIGRATION_STATE_STAGED);
  Serial.println("Migration: image staged and verified");
  return true;
}

uint8_t migrationProgressPercent() {
  if (stageTotal == 0) {
    return 0;
  }

  return (uint8_t)((stageWritten * 100) / stageTotal);
}

// --- Запись таблицы партиций ---

// Стирает сектор таблицы партиций и пишет туда новые слова.
//
// Через esp_flash_* так сделать нельзя: IDF считает таблицу партиций защищённой
// областью и при CONFIG_SPI_FLASH_DANGEROUS_WRITE_ABORTS просто вызывает abort().
// Поэтому идём тем же путём, что и сам IDF внутри: отключаем кэш и второе ядро
// и вызываем ROM-функции SPI-флеша. Код обязан лежать в IRAM — пока кэш выключен,
// выбираться из флеша за инструкциями нельзя. Данные и буфер чтения — в DRAM.
//
// Возвращает 0 при успехе, 1 — сбой стирания, 2 — сбой записи, 3 — сбой чтения.
IRAM_ATTR int rewritePartitionSectorRaw(uint32_t addr, uint32_t sector, const uint32_t *words,
                                        uint32_t wordCount, uint32_t *readback) {
  spi_flash_disable_interrupts_caches_and_other_cpu();

  int rc = 0;
  if (esp_rom_spiflash_unlock() != ESP_ROM_SPIFLASH_RESULT_OK) {
    rc = 1;
  }
  if (rc == 0 && esp_rom_spiflash_erase_sector(sector) != ESP_ROM_SPIFLASH_RESULT_OK) {
    rc = 1;
  }
  if (rc == 0 && esp_rom_spiflash_write(addr, words, (int32_t)(wordCount * 4)) != ESP_ROM_SPIFLASH_RESULT_OK) {
    rc = 2;
  }
  if (rc == 0) {
    esp_rom_spiflash_wait_idle(&g_rom_flashchip);
    if (esp_rom_spiflash_read(addr, readback, (int32_t)(wordCount * 4)) != ESP_ROM_SPIFLASH_RESULT_OK) {
      rc = 3;
    }
  }

  spi_flash_enable_interrupts_caches_and_other_cpu();
  return rc;
}

// Кладёт таблицу в сектор и сверяет её чтением обратно.
// 0 — записано и совпало, иначе код ошибки (4 — не совпало).
int writePartitionSector(const uint8_t *image, String &error) {
  uint32_t words[PARTITION_TABLE_SIZE / 4] = {};
  memcpy(words, image, PARTITION_TABLE_SIZE);

  uint32_t readback[PARTITION_TABLE_SIZE / 4] = {};
  int rc = rewritePartitionSectorRaw(PARTITION_TABLE_ADDR, PARTITION_TABLE_SECTOR >> 12,
                                     words, PARTITION_TABLE_SIZE / 4, readback);
  if (rc != 0) {
    error = "не удалось записать сектор таблицы";
    return rc;
  }

  if (memcmp(words, readback, PARTITION_TABLE_SIZE) != 0) {
    error = "таблица не совпала при проверке";
    return 4;
  }

  return 0;
}

bool writePartitionTable(String &error) {
  PartitionTableImage table = {};
  buildPartitionTable(table);

  uint8_t original[PARTITION_TABLE_SIZE] = {};
  if (esp_flash_read(NULL, original, PARTITION_TABLE_ADDR, sizeof(original)) != ESP_OK) {
    error = "не удалось прочитать текущую таблицу";
    return false;
  }

  if (writePartitionSector((const uint8_t *)&table, error) == 0) {
    setMigrationState(MIGRATION_STATE_TABLE_WRITTEN);
    Serial.println("Migration: partition table written and verified");
    return true;
  }

  // Не получилось — возвращаем заводскую таблицу на место.
  Serial.print("Migration: table write failed (");
  Serial.print(error);
  Serial.println("), restoring factory table");
  String restoreError;
  if (writePartitionSector(original, restoreError) != 0) {
    Serial.print("Migration: cannot restore factory table: ");
    Serial.println(restoreError);
  }
  return false;
}

// --- Переключение загрузки на новый слот (после перезагрузки с новой таблицей) ---

bool finishMigrationAfterTableWrite(String &error) {
  const esp_partition_t *target = esp_partition_find_first(
      ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);

  if (target == nullptr || target->size != NEW_APP1_SIZE) {
    error = "новая разметка не применилась";
    return false;
  }

  uint8_t header[8] = {};
  if (esp_flash_read(NULL, header, target->address, sizeof(header)) != ESP_OK ||
      !looksLikeFirmware(header, sizeof(header))) {
    error = "в новом слоте нет прошивки";
    return false;
  }

  if (esp_ota_set_boot_partition(target) != ESP_OK) {
    error = "не удалось переключить загрузку";
    return false;
  }

  setMigrationState(MIGRATION_STATE_DONE);
  Serial.println("Migration: boot switched to the new slot");
  return true;
}

// Вызывается при старте: доводит до конца шаги, между которыми устройство перезагружали.
// true — начата перезагрузка, дальше работать не нужно.
bool handleMigrationBootStep() {
  int state = migrationState();

  if (state == MIGRATION_STATE_TABLE_WRITTEN) {
    String error;

    if (finishMigrationAfterTableWrite(error)) {
      Serial.println("Migration: rebooting into the new firmware");
      delay(300);
      ESP.restart();
      return true;
    }

    // Не получилось — оставляем устройство рабочим на текущей прошивке.
    Serial.print("Migration: cannot switch boot: ");
    Serial.println(error);
    setMigrationState(0);
  }

  return false;
}

#endif // PARTITION_MIGRATION_H
