#ifndef MIGRATION_WIZARD_H
#define MIGRATION_WIZARD_H

// Страница перехода V3 → V4, которую отдаёт прошивка перехода по адресу "/".
//
// Зачем она в образе, а не в файловой системе: раздел ФС на этом шаге ещё заводской
// (в нём интерфейс V3 и /config.json владельца), и форматировать его нельзя. Страница
// из PROGMEM работает даже тогда, когда ФС не смонтирована или стёрта.
//
// Без неё владелец видел на "/" только номер версии: домашнюю сеть и ключ устройства
// некуда было ввести, а без них блок не выходит на сервис и не забирает разрешение
// на переход. Поэтому все шаги собраны здесь, а данные берутся из уже существующих
// ручек: /api/migration, /wifi/scan, /wifi/auto, /api/provision, /ota/check, /api/migrate.

#include <Arduino.h>
#include <ESPAsyncWebServer.h>
#include "config/PROPS.h"

static const char DED_CORE_MIGRATION_WIZARD_PAGE[] PROGMEM = R"HTML(<!doctype html>
<html lang="ru"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>DED CORE — переход на V4</title>
<style>
body{font-family:system-ui,sans-serif;background:#111;color:#eee;margin:0;padding:16px;line-height:1.45}
h1{font-size:20px;margin:0 0 4px}
.sub{color:#999;font-size:13px;margin:0 0 16px}
.card{background:#1c1c1c;border:1px solid #333;border-radius:10px;padding:14px;margin-bottom:12px}
.card h2{font-size:15px;margin:0 0 8px;display:flex;align-items:center;gap:8px}
.num{background:#c8102e;color:#fff;border-radius:50%;width:22px;height:22px;display:inline-flex;
align-items:center;justify-content:center;font-size:12px;flex:0 0 auto}
.row{display:flex;justify-content:space-between;gap:12px;font-size:14px;padding:3px 0}
.dim{color:#999}
.ok{color:#5bd66f}.bad{color:#ef5b5b}
label{display:block;margin:10px 0 5px;font-size:13px;color:#aaa}
input{width:100%;box-sizing:border-box;background:#0d0d0d;border:1px solid #444;border-radius:7px;
color:#eee;padding:10px;font-size:15px}
button{margin-top:10px;background:#c8102e;color:#fff;border:0;border-radius:8px;padding:11px 16px;
font-size:14px;cursor:pointer}
button.ghost{background:#333}
button:disabled{opacity:.45;cursor:default}
.net{display:block;width:100%;text-align:left;background:#262626;margin-top:6px;font-size:13px;
padding:9px 11px}
.hint{font-size:12px;color:#8a8a8a;margin:8px 0 0}
pre{white-space:pre-wrap;word-break:break-word;font-size:12px;color:#9ad;margin:8px 0 0;
max-height:130px;overflow:auto}
.bar{height:8px;background:#262626;border-radius:5px;overflow:hidden;margin:10px 0 6px}
.bar i{display:block;height:100%;width:0;background:#c8102e;transition:width .3s}
a{color:#ff8a7a}
</style></head>
<body>
<h1>DED CORE — переход на V4</h1>
<p class="sub">Прошивка перехода. Здесь настраивается домашняя сеть и ключ устройства,
после чего блок сам сменит разметку флеша и получит полную прошивку.</p>

<div class="card">
  <h2>Состояние</h2>
  <div class="row"><span class="dim">Прошивка</span><span id="s-fw">—</span></div>
  <div class="row"><span class="dim">Разметка флеша</span><span id="s-layout">—</span></div>
  <div class="row"><span class="dim">Ключ устройства</span><span id="s-key">—</span></div>
  <div class="row"><span class="dim">Сеть с интернетом</span><span id="s-wifi">—</span></div>
  <div class="row"><span class="dim">Переход</span><span id="s-state">—</span></div>
  <div class="bar"><i id="s-bar"></i></div>
  <div class="hint" id="s-step">—</div>
</div>

<div class="card">
  <h2><span class="num">1</span> Сеть блока</h2>
  <p class="hint">Телефон или компьютер сейчас подключён к точке доступа самого блока:
  интернета у него нет. Интернет блоку даст обычная домашняя сеть Wi-Fi, а не телефон.</p>
</div>

<div class="card">
  <h2><span class="num">2</span> Домашняя сеть с интернетом</h2>
  <p class="hint">Сеть 2,4 ГГц: блок не видит 5 ГГц. После сохранения точка доступа блока
  переедет на канал домашней сети, и этот компьютер отвалится от блока — это нормально.</p>
  <button id="scan" class="ghost">Найти сети</button>
  <div id="nets"></div>
  <label>Имя сети (SSID)</label>
  <input id="ssid" autocomplete="off" spellcheck="false">
  <label>Пароль</label>
  <input id="pass" type="password" autocomplete="off">
  <button id="save-wifi">Сохранить и подключиться</button>
  <pre id="wifi-log"></pre>
</div>

<div class="card">
  <h2><span class="num">3</span> Ключ устройства</h2>
  <div class="row"><span class="dim">MAC блока</span><span id="mac">—</span></div>
  <p class="hint">Ключ выдаёт приложение DED CORE CONTROL для этого MAC. Без ключа блок
  не имеет права спрашивать у сервиса разрешение на переход.</p>
  <label>Ключ устройства</label>
  <input id="key" autocomplete="off" spellcheck="false" placeholder="64 символа">
  <button id="save-key">Сохранить ключ</button>
  <pre id="key-log"></pre>
</div>

<div class="card">
  <h2><span class="num">4</span> Разрешение сервиса</h2>
  <p class="hint">Переход разрешается в мастерской приложения. Здесь — проверка, что блок
  это разрешение получил.</p>
  <button id="check">Проверить обновление</button>
  <pre id="check-log"></pre>
</div>

<div class="card">
  <h2><span class="num">5</span> Переход</h2>
  <p class="hint">Во время перехода нельзя отключать питание: если оно пропадёт в момент
  записи таблицы разделов, блок придётся подключать по проводу. Двигатель должен быть
  заглушён.</p>
  <button id="start" disabled>Начать переход</button>
  <div class="hint" id="start-why">Ждём сеть, ключ и разрешение сервиса.</div>
  <pre id="mig-log"></pre>
</div>

<div class="card">
  <h2>Обновление и файловая система</h2>
  <p class="hint">Заливка прошивки и встроенного интерфейса — на
  <a href="/update">странице обновления</a>. После перехода раздел файловой системы пуст:
  интерфейс V4 заливается туда же, кнопкой «Обновить файловую систему».</p>
</div>

<script>
var KEYSTORE = 'dedcore-device-key';
var $ = function (id) { return document.getElementById(id); };

function storedKey() {
  var v = $('key').value.trim();
  if (!v) { try { v = (localStorage.getItem(KEYSTORE) || '').trim(); } catch (e) { v = ''; } }
  return v;
}

function headers() {
  var k = storedKey();
  return k ? { 'X-Device-Key': k } : {};
}

function log(id, text) { $(id).textContent = text; }

function fail(id, err) {
  log(id, 'Ошибка: ' + (err && err.message ? err.message : err));
}

function get(url, opts) {
  var o = opts || {};
  o.headers = Object.assign({}, headers(), o.headers || {});
  return fetch(url, o).then(function (r) {
    return r.text().then(function (t) {
      if (!r.ok) { throw new Error((t || r.status).toString().slice(0, 300)); }
      return t;
    });
  });
}

function post(url, body) {
  return get(url, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(body)
  });
}

var lastState = null;

function paint(s) {
  lastState = s;
  var allowed = !!s.serviceAllowed;

  $('s-fw').textContent = s.firmware || '—';
  $('s-layout').textContent = Math.round((s.appSlotSize || 0) / 1024) + ' КБ → ' +
                              Math.round((s.newAppSlotSize || 0) / 1024) + ' КБ';
  $('s-layout').className = s.needed ? 'bad' : 'ok';

  $('s-wifi').textContent = s.wifiConnected ? 'есть' : ('нет (' + (s.wifiStatus || '—') + ')');
  $('s-wifi').className = s.wifiConnected ? 'ok' : 'bad';

  $('s-key').textContent = s.deviceKeySet ? 'сохранён' : 'нет';
  $('s-key').className = s.deviceKeySet ? 'ok' : 'bad';

  var stepText = s.step || '—';
  var pct = s.progress || 0;

  if (!s.needed) {
    $('s-state').textContent = 'переход выполнен';
    $('s-state').className = 'ok';
    $('s-step').textContent = 'Блок работает на новой разметке.';
  } else if (s.running) {
    $('s-state').textContent = 'выполняется';
    $('s-state').className = 'bad';
    $('s-step').textContent = stepText + ' — ' + pct + '%';
  } else {
    $('s-state').textContent = 'ожидает';
    $('s-state').className = 'dim';
    $('s-step').textContent = s.step || 'Условия перехода ещё не выполнены.';
  }

  $('s-bar').style.width = (!s.needed ? 100 : pct) + '%';

  var ready = s.needed && !s.running && allowed && s.wifiConnected && s.rpm <= 100;
  $('start').disabled = !ready;

  if (!s.needed) {
    $('start-why').textContent = 'Переход уже выполнен.';
  } else if (s.running) {
    $('start-why').textContent = 'Идёт переход: ' + stepText + ' (' + pct + '%).';
  } else if (!s.wifiConnected) {
    $('start-why').textContent = 'Не хватает сети с интернетом — шаг 2.';
  } else if (!allowed) {
    $('start-why').textContent = 'Сервис ещё не разрешил переход — шаг 4.';
  } else if (s.rpm > 100) {
    $('start-why').textContent = 'Двигатель запущен: переход запрещён.';
  } else {
    $('start-why').textContent = 'Условия выполнены — можно начинать.';
  }

  if (s.error) { $('mig-log').textContent = s.error; }
}

function pollMigration() {
  return get('/api/migration').then(function (t) {
    paint(JSON.parse(t));
  }).catch(function (e) {
    $('s-state').textContent = 'состояние недоступно';
    $('s-step').textContent = e.message || 'ошибка';
  });
}

function refreshStatus() {
  return get('/api/status').then(function (t) {
    var s = JSON.parse(t);
    $('mac').textContent = s.mac || '—';
    if (!storedKey() && s.pairCode) { $('key-log').textContent = 'Код сопряжения: ' + s.pairCode; }
  }).catch(function (e) {
    $('key-log').textContent = 'Состояние недоступно: ' + (e.message || 'ошибка');
  });
}

$('scan').onclick = function () {
  var btn = this;
  btn.disabled = true;
  log('wifi-log', 'Ищем сети…');
  get('/wifi/scan').then(function (t) {
    var list = JSON.parse(t).networks || [];
    $('nets').textContent = '';
    list.sort(function (a, b) { return b.rssi - a.rssi; }).forEach(function (n) {
      var b = document.createElement('button');
      b.className = 'net';
      b.textContent = n.ssid + '  ·  ' + n.rssi + ' дБм' + (n.secure ? '  ·  ' + n.channel : '  ·  открытая');
      b.onclick = function () { $('ssid').value = n.ssid; $('pass').focus(); };
      $('nets').appendChild(b);
    });
    log('wifi-log', list.length ? 'Выберите сеть или введите имя вручную.' : 'Сетей не видно — введите имя вручную.');
  }).catch(function (e) {
    fail('wifi-log', e);
  }).then(function () {
    btn.disabled = false;
  });
};

$('save-wifi').onclick = function () {
  var ssid = $('ssid').value.trim();
  if (!ssid) { log('wifi-log', 'Введите имя сети.'); return; }
  var btn = this;
  btn.disabled = true;
  log('wifi-log', 'Сохраняем и подключаемся…');
  var url = '/wifi/auto?ssid=' + encodeURIComponent(ssid) +
            '&pass=' + encodeURIComponent($('pass').value) + '&enabled=1';
  get(url).then(function (t) {
    log('wifi-log', t);
    setTimeout(pollMigration, 4000);
  }).catch(function (e) {
    fail('wifi-log', e);
  }).then(function () {
    btn.disabled = false;
  });
};

$('save-key').onclick = function () {
  var key = $('key').value.trim();
  if (key.length < 32) { log('key-log', 'Ключ короче 32 символов — проверьте, что скопирован целиком.'); return; }
  var btn = this;
  btn.disabled = true;
  log('key-log', 'Сохраняем ключ…');
  post('/api/provision', { key: key }).then(function (t) {
    try { localStorage.setItem(KEYSTORE, key); } catch (e) { /* приватный режим браузера */ }
    log('key-log', 'Ключ сохранён. ' + t);
    refreshStatus();
  }).catch(function (e) {
    fail('key-log', e);
  }).then(function () {
    btn.disabled = false;
  });
};

$('check').onclick = function () {
  var btn = this;
  btn.disabled = true;
  log('check-log', 'Отправляем заявку на проверку…');
  get('/ota/check?force=1').then(function (t) {
    log('check-log', 'Проверка запущена: ' + t);
    // Проверка идёт в фоновой задаче: рукопожатие TLS занимает секунды, поэтому ответ
    // сервиса забираем опросом, а не ждём его в этом же запросе.
    var tries = 0;
    var timer = setInterval(function () {
      tries++;
      get('/api/migration').then(function (m) {
        var s = JSON.parse(m);
        paint(s);
        if (s.serviceAllowed) {
          clearInterval(timer);
          log('check-log', 'Сервис разрешил переход. Блок начнёт его сам в течение минуты; ' +
            'можно нажать «Начать переход» — не отключайте питание.');
        } else if (tries >= 10) {
          clearInterval(timer);
          log('check-log', 'Разрешения пока нет. Проверьте ключ (шаг 3) и сеть (шаг 2): ' +
            'без них сервис блок не узнаёт.');
        }
      }).catch(function () {});
    }, 3000);
  }).catch(function (e) {
    fail('check-log', e);
  }).then(function () {
    btn.disabled = false;
  });
};

$('start').onclick = function () {
  var btn = this;
  btn.disabled = true;
  log('mig-log', 'Запускаем переход…');
  post('/api/migrate', { confirm: true }).then(function (t) {
    log('mig-log', t + ' Не отключайте питание.');
    pollMigration();
  }).catch(function (e) {
    fail('mig-log', e);
  });
};

(function init() {
  try {
    var k = localStorage.getItem(KEYSTORE);
    if (k) { $('key').value = k; }
  } catch (e) { /* приватный режим браузера */ }

  refreshStatus();
  pollMigration();

  setInterval(pollMigration, 2000);
})();
</script>
</body></html>)HTML";

void registerMigrationWizardRoute(AsyncWebServer &server) {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send_P(200, "text/html", DED_CORE_MIGRATION_WIZARD_PAGE);
  });
}

#endif // MIGRATION_WIZARD_H
