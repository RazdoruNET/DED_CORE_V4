#ifndef MIGRATION_WIZARD_H
#define MIGRATION_WIZARD_H

// Страница перехода V3 → V4, которую отдаёт прошивка перехода по адресу "/".
//
// Зачем она в образе, а не в файловой системе: раздел ФС на этом шаге ещё заводской
// (в нём интерфейс V3 и /config.json владельца), и форматировать его нельзя. Страница
// из PROGMEM работает даже тогда, когда ФС не смонтирована или стёрта.
//
// Без неё владелец видел на "/" только номер версии: домашнюю сеть и код мастера
// некуда было ввести, а без них блок не выходит на сервис и не забирает разрешение
// на переход. Теперь визард просит только Wi-Fi и одноразовый код мастера: блок сам
// передаёт сервису код и MAC и получает правила перехода.
// Ручки: /api/migration, /api/migration/redeem, /wifi/scan, /wifi/auto, /api/status.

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
button.is-busy{position:relative;padding-left:38px}
button.is-busy:before{content:"";position:absolute;left:14px;top:50%;width:14px;height:14px;
margin-top:-7px;border:2px solid rgba(255,255,255,.35);border-top-color:#fff;border-radius:50%;
animation:spin .8s linear infinite}
@keyframes spin{to{transform:rotate(360deg)}}
.scan-state{font-size:12px;color:#aaa;margin-top:8px;min-height:16px}
.scan-state.ok{color:#5bd66f}.scan-state.bad{color:#ef5b5b}
.conn-ok{display:none;align-items:center;justify-content:space-between;gap:10px;flex-wrap:wrap;
font-size:14px}
.conn-actions{display:flex;gap:8px;flex-wrap:wrap}
button.small{margin-top:0;padding:7px 11px;font-size:12px}
.net{display:block;width:100%;text-align:left;background:#262626;margin-top:6px;font-size:13px;
padding:9px 11px}
.hint{font-size:12px;color:#8a8a8a;margin:8px 0 0}
pre{white-space:pre-wrap;word-break:break-word;font-size:12px;color:#9ad;margin:8px 0 0;
max-height:130px;overflow:auto}
.bar{height:8px;background:#262626;border-radius:5px;overflow:hidden;margin:10px 0 6px}
.bar i{display:block;height:100%;width:0;background:#c8102e;transition:width .3s}
.bar.indeterminate i{width:35%;animation:slide 1.1s ease-in-out infinite}
.bar.busy i{background:repeating-linear-gradient(45deg,#c8102e 0 12px,#8f0b20 12px 24px);
background-size:34px 34px;animation:stripes .7s linear infinite}
@keyframes slide{0%{margin-left:-35%}100%{margin-left:100%}}
@keyframes stripes{from{background-position:0 0}to{background-position:34px 0}}
a{color:#ff8a7a}
</style></head>
<body>
<h1>DED CORE — переход на V4</h1>
<p class="sub">Прошивка перехода. Укажите домашнюю сеть с интернетом и одноразовый код
мастера — блок сам передаст код сервису, привяжется к вашей учётной записи и обновится.</p>
<p class="hint" style="margin:-8px 0 12px">Страница перехода, версия 3</p>

<div class="card">
  <h2>Состояние</h2>
  <div class="row"><span class="dim">Прошивка</span><span id="s-fw">—</span></div>
  <div class="row"><span class="dim">Разметка флеша</span><span id="s-layout">—</span></div>
  <div class="row"><span class="dim">Сеть с интернетом</span><span id="s-wifi">—</span></div>
  <div class="row"><span class="dim">Код мастера</span><span id="s-code">—</span></div>
  <div class="row"><span class="dim">Переход</span><span id="s-state">—</span></div>
  <div class="row"><span class="dim">MAC блока</span><span id="mac">—</span></div>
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
  <div id="net-connected" class="conn-ok">
    <span class="ok">✓ Связь установлена</span>
    <span class="conn-actions">
      <button id="net-change" class="ghost small">Изменить</button>
      <button id="net-forget" class="ghost small">Стереть данные подключения</button>
    </span>
  </div>
  <div id="net-form">
    <p class="hint">Сеть 2,4 ГГц: блок не видит 5 ГГц. После подключения к домашней сети
    (кнопка «Проверить» или «Обновиться») точка доступа переедет на её канал, и связь
    с блоком на пару секунд пропадёт — она восстановится сама.</p>
    <button id="scan" class="ghost">Найти сети</button>
    <div class="scan-state" id="scan-state"></div>
    <div id="nets"></div>
    <label>Имя сети (SSID)</label>
    <input id="ssid" autocomplete="off" spellcheck="false">
    <label>Пароль</label>
    <input id="pass" type="password" autocomplete="off">
    <button id="check" class="ghost">Проверить подключение к интернету</button>
    <div class="scan-state" id="check-state"></div>
  </div>
</div>

<div class="card">
  <h2><span class="num">3</span> Код мастера и переход</h2>
  <p class="hint">Одноразовый код мастер выдал для вашей учётной записи в мастерской
  (он также приходит уведомлением). Введите код — дальше всё произойдёт автоматически:
  блок передаст сервису код и MAC, привяжется к учётной записи и обновится до V4.</p>
  <label>Одноразовый код от мастера</label>
  <input id="code" autocomplete="off" spellcheck="false" placeholder="XXXX-XXXX-XXXX">
  <button id="start">Обновиться</button>
  <div class="hint" id="start-why">Двигатель должен быть заглушён; во время перехода
  нельзя отключать питание.</div>
  <pre id="mig-log"></pre>
</div>

<div class="card">
  <h2>Обновление и файловая система</h2>
  <p class="hint">Заливка прошивки и встроенного интерфейса — на
  <a href="/update">странице обновления</a>. После перехода раздел файловой системы пуст:
  интерфейс V4 заливается туда же, кнопкой «Обновить файловую систему».</p>
</div>

<script>
var $ = function (id) { return document.getElementById(id); };

var startBusy = false;
var startClickedAt = 0;
var lastStatus = null;
var busyKey = '';
var busySince = 0;

function busyElapsed(key) {
  if (busyKey !== key) { busyKey = key; busySince = Date.now(); return 0; }
  return Math.round((Date.now() - busySince) / 1000);
}

function log(id, text) { $(id).textContent = text; }

function fail(id, err) {
  log(id, 'Ошибка: ' + (err && err.message ? err.message : err));
}

function get(url, opts) {
  return fetch(url, opts).then(function (r) {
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

// Смена канала точки доступа на время подключения к домашней сети обрывает связь
// с браузером: браузеры сообщают об этом по-разному, и это не ошибка действия.
function isNetworkError(message) {
  return /Failed to fetch|Load failed|NetworkError|Network request failed/i.test(message || '');
}

function wifiStatusText(status) {
  if (status === 'network_not_found') { return 'сеть не найдена'; }
  if (status === 'connect_failed') { return 'сеть отклонила пароль'; }
  if (status === 'connecting') { return 'подключаемся'; }
  return status || '—';
}

var checkBusy = false;
var checkClickedAt = 0;
var netFormForceOpen = false;

function paintNetConnection(s) {
  var connected = !!s.wifiConnected || !!s.netCheckOk;

  if (!connected) {
    netFormForceOpen = false;
  }

  var collapsed = connected && !netFormForceOpen;
  $('net-form').style.display = collapsed ? 'none' : '';
  $('net-connected').style.display = collapsed ? 'flex' : 'none';
}

$('net-change').onclick = function () {
  netFormForceOpen = true;
  paintNetConnection(lastStatus || {});
  $('ssid').focus();
};

$('net-forget').onclick = function () {
  var btn = this;
  var changeBtn = $('net-change');
  btn.disabled = true;
  changeBtn.disabled = true;

  fetch('/api/migration/wifi/clear', { method: 'POST' }).then(function (r) {
    return r.text().then(function (t) {
      if (!r.ok) { throw new Error((t || r.status).toString().slice(0, 300)); }
      netFormForceOpen = false;
      $('check-state').textContent = 'Данные подключения стёрты.';
      $('check-state').className = 'scan-state';
      pollMigration();
    });
  }).catch(function (e) {
    $('check-state').textContent = 'Ошибка: ' + (e && e.message ? e.message : e);
    $('check-state').className = 'scan-state bad';
  }).then(function () {
    btn.disabled = false;
    changeBtn.disabled = false;
  });
};

function paintNetCheck(s) {
  var btn = $('check');

  if (s.netCheckRunning) {
    checkBusy = false;
    btn.disabled = true;
    btn.classList.add('is-busy');
    btn.textContent = 'Проверяем…';
    $('check-state').textContent = s.netCheckStage || 'Проверяем подключение…';
    $('check-state').className = 'scan-state dim';
    return;
  }

  if (checkBusy && !s.netCheckOk && !s.netCheckError && Date.now() - checkClickedAt < 5000) {
    // Запрос на проверку ещё в пути, а опрос успел вернуть прежнее состояние.
    return;
  }

  checkBusy = false;
  btn.disabled = false;
  btn.classList.remove('is-busy');
  btn.textContent = 'Проверить подключение к интернету';

  if (s.netCheckError) {
    $('check-state').textContent = 'Ошибка: ' + s.netCheckError;
    $('check-state').className = 'scan-state bad';
  } else if (s.netCheckOk) {
    $('check-state').textContent = 'Интернет есть: ' + (s.netCheckStage || 'сервис отвечает');
    $('check-state').className = 'scan-state ok';
  } else {
    $('check-state').textContent = '';
    $('check-state').className = 'scan-state';
  }
}

function paint(s) {
  $('s-fw').textContent = s.firmware || '—';
  $('s-layout').textContent = Math.round((s.appSlotSize || 0) / 1024) + ' КБ → ' +
                              Math.round((s.newAppSlotSize || 0) / 1024) + ' КБ';
  $('s-layout').className = s.needed ? 'bad' : 'ok';

  $('s-wifi').textContent = s.wifiConnected ? 'есть' : ('нет (' + wifiStatusText(s.wifiStatus) + ')');
  $('s-wifi').className = s.wifiConnected ? 'ok' : 'bad';

  var codeText = 'ожидает';
  var codeClass = 'dim';

  if (s.codeAccepted) { codeText = 'принят'; codeClass = 'ok'; }
  else if (s.redeeming) { codeText = 'проверяем'; codeClass = 'dim'; }
  else if (s.codeError) { codeText = 'ошибка'; codeClass = 'bad'; }
  else if (s.deviceKeySet) { codeText = 'сохранён'; codeClass = 'ok'; }

  $('s-code').textContent = codeText;
  $('s-code').className = codeClass;

  var stepText = s.step || '';
  var pct = s.progress || 0;
  var barClass = 'bar';

  if (!s.needed) {
    busyKey = '';
    $('s-state').textContent = 'переход выполнен';
    $('s-state').className = 'ok';
    $('s-step').textContent = 'Блок работает на новой разметке.';
  } else if (s.running) {
    var runSec = busyElapsed('run');
    $('s-state').textContent = 'выполняется';
    $('s-state').className = 'bad';
    $('s-step').textContent = (stepText || 'Загрузка образа') + ' — ' + pct + '%' +
      (pct > 0 ? '' : ' (' + runSec + ' с)');
    barClass = 'bar busy';
  } else if (s.redeeming) {
    var redeemSec = busyElapsed('redeem');
    $('s-state').textContent = 'проверяем код';
    $('s-state').className = 'dim';
    $('s-step').textContent = (stepText || 'Блок обращается к сервису…') + ' (' + redeemSec + ' с)';
    barClass = 'bar indeterminate';
  } else if (s.codeAccepted && s.error) {
    busyKey = '';
    $('s-state').textContent = 'ошибка';
    $('s-state').className = 'bad';
    $('s-step').textContent = 'Ошибка перехода: ' + s.error;
  } else if (s.codeAccepted) {
    var acceptedSec = busyElapsed('accepted');
    $('s-state').textContent = 'код принят';
    $('s-state').className = 'ok';
    $('s-step').textContent = (stepText || 'Переход начнётся автоматически.') + ' (' + acceptedSec + ' с)';
    barClass = 'bar indeterminate';
  } else {
    busyKey = '';
    $('s-state').textContent = 'ожидает';
    $('s-state').className = 'dim';
    $('s-step').textContent = s.codeError || s.step ||
      'Укажите домашний Wi-Fi и одноразовый код мастера.';
  }

  $('s-bar').parentNode.className = barClass;
  $('s-bar').style.width = (!s.needed ? 100 : pct) + '%';

  if (startBusy && (s.running || s.redeeming || s.codeAccepted || s.codeError || s.error)) {
    startBusy = false;
  } else if (startBusy && Date.now() - startClickedAt > 5000) {
    startBusy = false;
  }

  var busy = s.running || s.redeeming || (s.codeAccepted && !s.error);
  $('start').disabled = !s.needed || busy || s.rpm > 100 || startBusy;

  if (!s.needed) {
    $('start-why').textContent = 'Переход уже выполнен.';
  } else if (s.running) {
    $('start-why').textContent = 'Идёт переход: ' + stepText + ' (' + pct + '%). Не отключайте питание.';
  } else if (s.redeeming) {
    $('start-why').textContent = 'Проверяем код на сервисе…';
  } else if (s.codeAccepted && s.error) {
    $('start-why').textContent = 'Ошибка перехода: ' + s.error + ' Можно нажать «Обновиться» ещё раз.';
  } else if (s.codeAccepted) {
    $('start-why').textContent = 'Код принят — переход начнётся автоматически. Не отключайте питание.';
  } else if (s.rpm > 100) {
    $('start-why').textContent = 'Двигатель запущен: обновиться нельзя.';
  } else if (s.codeError) {
    $('start-why').textContent = 'Ошибка: ' + s.codeError;
  } else {
    $('start-why').textContent = 'Укажите Wi-Fi и код мастера, затем нажмите «Обновиться».';
  }

  if (s.error) { log('mig-log', s.error); }
  else if (s.codeError) { log('mig-log', s.codeError); }

  paintNetConnection(s);
  paintNetCheck(s);
}

function pollMigration() {
  return get('/api/migration').then(function (t) {
    lastStatus = JSON.parse(t);
    paint(lastStatus);
  }).catch(function () {
    busyKey = '';
    $('s-state').textContent = 'нет связи';
    $('s-step').textContent = 'Блок не отвечает — проверьте подключение к его точке доступа.';
  });
}

function refreshStatus() {
  return get('/api/status').then(function (t) {
    var s = JSON.parse(t);
    $('mac').textContent = s.mac || '—';
  }).catch(function () {
    // После сохранения ключа /api/status из сети блока закрыт: MAC не критичен.
  });
}

var scanBusy = false;

function renderNetworks(list) {
  list = (list || []).slice().sort(function (a, b) { return b.rssi - a.rssi; });
  $('nets').textContent = '';

  list.forEach(function (n) {
    var b = document.createElement('button');
    b.className = 'net';
    b.textContent = n.ssid + '  ·  ' + n.rssi + ' дБм' + (n.secure ? '  ·  ' + n.channel : '  ·  открытая');
    b.onclick = function () { $('ssid').value = n.ssid; $('pass').focus(); };
    $('nets').appendChild(b);
  });

  $('scan-state').textContent = list.length
    ? 'Найдено сетей: ' + list.length + '. Выберите нужную.'
    : 'Сетей не видно — введите имя вручную.';
}

$('scan').onclick = function () {
  if (scanBusy) { return; }

  scanBusy = true;
  var btn = this;
  btn.disabled = true;
  btn.classList.add('is-busy');
  btn.textContent = 'Сканируем…';
  $('nets').textContent = '';
  $('scan-state').textContent = 'Ищем сети вокруг блока. Точка доступа на пару секунд переключит канал, и связь может пропасть — она восстановится сама.';

  var deadline = Date.now() + 60000;
  var lostLink = false;

  function done() {
    scanBusy = false;
    btn.disabled = false;
    btn.classList.remove('is-busy');
    btn.textContent = 'Найти сети';
  }

  function failed(message) {
    $('scan-state').textContent = 'Ошибка: ' + message + ' Введите имя сети вручную.';
    done();
  }

  function poll() {
    if (Date.now() > deadline) { failed('список сетей не пришёл'); return; }

    get('/wifi/scan?poll=1').then(function (t) {
      var d = JSON.parse(t);

      if (d.scanning) {
        if (lostLink) {
          lostLink = false;
          $('scan-state').textContent = 'Связь восстановлена, ждём результат сканирования…';
        }
        setTimeout(poll, 1200);
        return;
      }

      if (d.error) { failed(d.error); return; }

      renderNetworks(d.networks);
      done();
    }).catch(function () {
      // На время скана точка доступа меняет канал — браузер на несколько секунд
      // теряет с ней связь. Это нормально: ждём переподключения и спрашиваем снова.
      lostLink = true;
      $('scan-state').textContent = 'Ждём, пока устройство снова подключится к точке доступа блока…';
      setTimeout(poll, 1500);
    });
  }

  // Ответ на запуск может не дойти из-за смены канала — результат всё равно
  // заберём опросом.
  setTimeout(function () {
    get('/wifi/scan?start=1').catch(function () {});
    setTimeout(poll, 800);
  }, 30);
};

$('check').onclick = function () {
  var ssid = $('ssid').value.trim();

  if (!ssid) {
    $('check-state').textContent = 'Сначала укажите имя домашней сети Wi-Fi.';
    $('check-state').className = 'scan-state bad';
    return;
  }

  var btn = this;
  checkBusy = true;
  checkClickedAt = Date.now();
  btn.disabled = true;
  btn.classList.add('is-busy');
  btn.textContent = 'Проверяем…';
  $('check-state').textContent = 'Подключаемся к сети и проверяем интернет. Точка доступа на пару секунд переключит канал — связь восстановится сама.';
  $('check-state').className = 'scan-state dim';

  post('/api/migration/check', { ssid: ssid, pass: $('pass').value }).then(function () {
    setTimeout(pollMigration, 800);
  }).catch(function (e) {
    var msg = e && e.message ? e.message : String(e);

    // Обрыв связи из-за смены канала — не ошибка: итог придёт опросом состояния.
    if (isNetworkError(msg)) {
      setTimeout(pollMigration, 1200);
      return;
    }

    checkBusy = false;
    $('check-state').textContent = 'Ошибка: ' + msg;
    $('check-state').className = 'scan-state bad';
    btn.disabled = false;
    btn.classList.remove('is-busy');
    btn.textContent = 'Проверить подключение к интернету';
  });
};

$('start').onclick = function () {
  var ssid = $('ssid').value.trim();
  var code = $('code').value.trim();

  if (!ssid) { log('mig-log', 'Введите имя домашней сети Wi-Fi.'); return; }
  if (code.length < 6) { log('mig-log', 'Введите одноразовый код от мастера.'); return; }

  var btn = this;
  startBusy = true;
  startClickedAt = Date.now();
  btn.disabled = true;
  log('mig-log', 'Сохраняем сеть и передаём код сервису…');

  post('/api/migration/redeem', { ssid: ssid, pass: $('pass').value, code: code }).then(function () {
    startBusy = false;
    log('mig-log', 'Код отправлен. Блок подключается к сети и начинает переход — не отключайте питание.');
    setTimeout(pollMigration, 1500);
  }).catch(function (e) {
    var msg = e && e.message ? e.message : String(e);

    // Ответ мог не дойти из-за смены канала точки доступа: это не отказ,
    // состояние проверки придёт следующим опросом.
    if (isNetworkError(msg)) {
      log('mig-log', 'Связь с блоком прервалась из-за переключения точки доступа — ждём восстановления…');
      setTimeout(pollMigration, 2000);
      return;
    }

    startBusy = false;
    fail('mig-log', e);
    btn.disabled = false;
  });
};

(function init() {
  refreshStatus();
  pollMigration();
  setInterval(pollMigration, 2000);
  // Раз в секунду обновляем счётчик ожидания, чтобы страница не выглядела зависшей.
  setInterval(function () { if (lastStatus) { paint(lastStatus); } }, 1000);
})();
</script>
</body></html>)HTML";

void registerMigrationWizardRoute(AsyncWebServer &server) {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    // Страница вшита в прошивку: после перепрошивки браузер должен брать новую
    // разметку, а не старую копию из кеша (иначе новых кнопок на странице нет).
    AsyncWebServerResponse *response =
        request->beginResponse_P(200, "text/html", DED_CORE_MIGRATION_WIZARD_PAGE);
    response->addHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    response->addHeader("Pragma", "no-cache");
    response->addHeader("Expires", "0");
    request->send(response);
  });
}

#endif // MIGRATION_WIZARD_H
