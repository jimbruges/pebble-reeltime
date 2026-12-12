// Gyotaku phone side: only the settings page. The fish are generated on
// the watch (src/c/fishgen); the watch is the source of truth for settings
// and sends them here when the page opens.
'use strict';

var VALID_INTERVALS = [60, 3600, 43200];

// ---- settings (phone cache; watch is source of truth) ------------------

var s_settings = {
  interval: 3600, border: 0, seedmode: 1,
  bgcolor: 255, fgcolor: 192, textcolor: 192, lw: 1, flick: 1, showstats: 1, vertical: 0, sound: 0,
};
var s_config_opener = null;

// Pebble 64-colour palette subset (GColor ARGB8 values).
var PALETTE_COLOR = [192, 193, 195, 197, 201, 204, 207, 213, 214, 226, 234,
                     240, 243, 244, 247, 248, 252, 254, 255];
var PALETTE_BW = [192, 255]; // black, white
var PALETTE = PALETTE_COLOR;

// Black & white watches (aplite, diorite, flint / Pebble 2 Duo) only get
// black and white swatches.
function watchIsBW() {
  try {
    var info = Pebble.getActiveWatchInfo && Pebble.getActiveWatchInfo();
    if (!info || !info.platform) return false;
    return ['aplite', 'diorite', 'flint'].indexOf(info.platform) >= 0;
  } catch (e) {
    return false;
  }
}

function c8v(v, dflt) {
  var n = parseInt(v, 10);
  if (!isFinite(n)) return dflt;
  return 192 | (n & 63); // force opaque
}

function lwv(v, dflt) {
  var n = parseInt(v, 10);
  if (n !== 1 && n !== 2 && n !== 3) return dflt;
  return n;
}

function sndv(v, dflt) {
  var n = parseInt(v, 10);
  if (n !== 0 && n !== 1 && n !== 2) return dflt;
  return n;
}

function cacheSettings(p) {
  if (p.SETTINGS !== undefined && VALID_INTERVALS.indexOf(p.SETTINGS) >= 0) {
    s_settings.interval = p.SETTINGS;
  }
  if (p.BORDER !== undefined) s_settings.border = p.BORDER ? 1 : 0;
  if (p.SEEDMODE !== undefined) s_settings.seedmode = p.SEEDMODE ? 1 : 0;
  if (p.BGCOLOR !== undefined) s_settings.bgcolor = c8v(p.BGCOLOR, s_settings.bgcolor);
  if (p.FGCOLOR !== undefined) s_settings.fgcolor = c8v(p.FGCOLOR, s_settings.fgcolor);
  if (p.TEXTCOLOR !== undefined) s_settings.textcolor = c8v(p.TEXTCOLOR, s_settings.textcolor);
  if (p.LINEWIDTH !== undefined) s_settings.lw = lwv(p.LINEWIDTH, s_settings.lw);
  if (p.FLICK !== undefined) s_settings.flick = p.FLICK ? 1 : 0;
  if (p.SHOWSTATS !== undefined) s_settings.showstats = p.SHOWSTATS ? 1 : 0;
  if (p.VERTICAL !== undefined) s_settings.vertical = p.VERTICAL ? 1 : 0;
  if (p.SOUND !== undefined) s_settings.sound = sndv(p.SOUND, s_settings.sound);
}

// ---- AppMessage from watch --------------------------------------------

Pebble.addEventListener('appmessage', function (e) {
  var p = e.payload;
  if (p.SETTINGS !== undefined || p.BGCOLOR !== undefined) {
    cacheSettings(p);
    console.log('settings from watch: interval=' + s_settings.interval +
        ' border=' + s_settings.border + ' seedmode=' + s_settings.seedmode +
        ' bg=' + s_settings.bgcolor + ' fish=' + s_settings.fgcolor +
        ' text=' + s_settings.textcolor + ' lw=' + s_settings.lw +
        ' flick=' + s_settings.flick);
    if (s_config_opener) {
      var o = s_config_opener;
      s_config_opener = null;
      o();
    }
  }
});

// ---- configuration page ------------------------------------------------

function gcss(v) {
  return 'rgb(' + (((v >> 4) & 3) * 85) + ',' + (((v >> 2) & 3) * 85) + ',' +
      ((v & 3) * 85) + ')';
}

function swatches(id, sel) {
  var h = '<div class="srow" id="' + id + '">';
  for (var i = 0; i < PALETTE.length; i++) {
    var v = PALETTE[i];
    h += '<i class="sw' + (v === sel ? ' sel' : '') + '" data-v="' + v +
        '" style="background:' + gcss(v) + '" onclick="pick(this)"></i>';
  }
  return h + '</div>';
}

function seg(id, cur, opts) {
  var h = '<div class="seg" id="' + id + '">';
  for (var i = 0; i < opts.length; i++) {
    h += '<b class="' + (opts[i][0] === cur ? 'on' : '') + '" data-v="' + opts[i][0] +
        '" onclick="segpick(this)">' + opts[i][1] + '</b>';
  }
  return h + '</div>';
}

function tog(id, on, title, note) {
  return '<label class="row"><span>' + title + (note ? '<small>' + note + '</small>' : '') +
      '</span><input type="checkbox" id="' + id + '"' + (on ? ' checked' : '') + '></label>';
}

function buildConfigHtml(s) {
  return [
    '<!DOCTYPE html><html><head><meta charset="utf-8">',
    '<meta name="viewport" content="width=device-width, initial-scale=1">',
    '<title>Gyotaku Settings</title><style>',
    '*{box-sizing:border-box}',
    'body{font-family:-apple-system,"Helvetica Neue",Helvetica,Arial,sans-serif;margin:0;',
    'padding:28px 20px 40px;background:#fff;color:#000;font-size:16px;line-height:1.3}',
    'h1{font-family:Georgia,"Times New Roman",serif;font-size:30px;font-weight:bold;margin:0}',
    'p.tag{font-family:Georgia,serif;font-style:italic;color:#666;margin:4px 0 0}',
    'h2{font-size:12px;letter-spacing:.12em;text-transform:uppercase;color:#000;',
    'margin:32px 0 0;padding-bottom:8px;border-bottom:2px solid #000}',
    '.row{display:flex;align-items:center;justify-content:space-between;gap:16px;',
    'padding:14px 0;border-bottom:1px solid #ddd;cursor:pointer}',
    '.row small{display:block;color:#777;font-size:13px;margin-top:3px}',
    '.lbl{padding:14px 0 10px}',
    '.seg{display:flex;border:1.5px solid #000;border-radius:8px;overflow:hidden}',
    '.seg b{flex:1;text-align:center;padding:10px 0;font-weight:normal;cursor:pointer;',
    'border-left:1.5px solid #000}',
    '.seg b:first-child{border-left:0}',
    '.seg b.on{background:#000;color:#fff}',
    '.blk{padding-bottom:14px;border-bottom:1px solid #ddd}',
    'input[type=checkbox]{-webkit-appearance:none;appearance:none;flex:none;width:46px;',
    'height:28px;border-radius:14px;border:1.5px solid #000;background:#fff;position:relative;',
    'margin:0;cursor:pointer;transition:background .15s}',
    'input[type=checkbox]:after{content:"";position:absolute;top:3px;left:3px;width:19px;',
    'height:19px;border-radius:50%;background:#000;transition:left .15s}',
    'input[type=checkbox]:checked{background:#000}',
    'input[type=checkbox]:checked:after{left:21px;background:#fff}',
    '.srow{display:flex;flex-wrap:wrap;gap:8px}',
    '.sw{width:30px;height:30px;border-radius:50%;cursor:pointer;border:1px solid #bbb}',
    '.sw.sel{outline:2px solid #000;outline-offset:2px}',
    'button{display:block;width:100%;padding:15px;font-size:16px;border-radius:8px;',
    'margin-top:12px;cursor:pointer;font-family:inherit}',
    'button.save{background:#000;color:#fff;border:1.5px solid #000;font-weight:bold;margin-top:32px}',
    'button.alt{background:#fff;color:#000;border:1.5px solid #000}',
    '</style></head><body>',
    '<h1>Gyotaku</h1>',
    '<p class="tag">A new fish, drawn on your wrist</p>',

    '<h2>New fish</h2>',
    '<div class="lbl">How often</div>',
    '<div class="blk">' + seg('ivseg', s.interval,
        [[60, 'Minute'], [3600, 'Hour'], [43200, '12 hours']]) + '</div>',
    tog('tsm', s.seedmode, 'Seed with the date and time',
        'Each hour and day gets its own fish and name. Off: a random named fish'),
    tog('flk', s.flick, 'Flick for a new fish', 'Lasts until the next one is due'),

    '<h2>Layout</h2>',
    tog('vrt', s.vertical, 'Vertical', 'A bigger fish, with the time and date beside it'),
    tog('bd', s.border, 'Border', ''),
    tog('sst', s.showstats, 'Show how each fish was made',
        'Briefly, in place of the date'),

    '<h2>Sound</h2>',
    '<div class="lbl">Pencil scribbling while a fish is drawn</div>',
    '<div class="blk">' + seg('sndseg', s.sound, [[0, 'Off'], [1, 'Quiet'], [2, 'Normal']]) +
        '</div>',

    '<h2>Look</h2>',
    '<div class="lbl">Line</div>',
    '<div class="blk">' + seg('lwseg', s.lw, [[1, 'Thin'], [2, 'Normal'], [3, 'Bold']]) + '</div>',
    '<div class="lbl">Background</div><div class="blk">' + swatches('bgs', s.bgcolor) + '</div>',
    '<div class="lbl">Fish</div><div class="blk">' + swatches('fgs', s.fgcolor) + '</div>',
    '<div class="lbl">Text</div><div class="blk">' + swatches('txs', s.textcolor) + '</div>',
    '<button class="alt" onclick="rand()">' +
        (PALETTE.length < 3 ? 'Invert' : 'Random colours') + '</button>',

    '<button class="save" onclick="save()">Save</button>',
    '<script>',
    'var PALETTE=' + JSON.stringify(PALETTE) + ';',
    'function pick(el){var r=el.parentNode,k=r.getElementsByClassName("sw");',
    'for(var i=0;i<k.length;i++)k[i].className="sw";el.className="sw sel";}',
    'function segpick(el){var k=el.parentNode.getElementsByTagName("b");',
    'for(var i=0;i<k.length;i++)k[i].className="";el.className="on";}',
    'function segv(id){return parseInt(document.querySelector("#"+id+" b.on").getAttribute("data-v"),10);}',
    'function pickv(id,v){var r=document.getElementById(id),k=r.getElementsByClassName("sw");',
    'for(var i=0;i<k.length;i++)k[i].className=k[i].getAttribute("data-v")==String(v)?"sw sel":"sw";}',
    'function rand(){if(PALETTE.length<3){var b=sel("bgs")==PALETTE[0]?1:0;',
    'pickv("bgs",PALETTE[b]);pickv("fgs",PALETTE[1-b]);pickv("txs",PALETTE[1-b]);return;}',
    'var out=[];while(out.length<3){var v=PALETTE[Math.floor(Math.random()*PALETTE.length)];',
    'if(out.indexOf(v)<0)out.push(v);}',
    'pickv("bgs",out[0]);pickv("fgs",out[1]);pickv("txs",out[2]);}',
    'function sel(id){var e=document.getElementById(id).getElementsByClassName("sel")[0];',
    'return e?parseInt(e.getAttribute("data-v"),10):192;}',
    'function chk(id){return document.getElementById(id).checked?1:0;}',
    'function save(){',
    'var p={interval:segv("ivseg"),border:chk("bd"),seedmode:chk("tsm"),flick:chk("flk"),',
    'showstats:chk("sst"),vertical:chk("vrt"),lw:segv("lwseg"),sound:segv("sndseg"),',
    'bgcolor:sel("bgs"),fgcolor:sel("fgs"),textcolor:sel("txs")};',
    'var r=encodeURIComponent(JSON.stringify(p));',
    'var m=location.href.match(/[?&]return_to=([^&]*)/);',
    'location.href=m?decodeURIComponent(m[1])+r:"pebblejs://close#"+r;',
    '}',
    '</script></body></html>',
  ].join('');
}

Pebble.addEventListener('showConfiguration', function () {
  console.log('showConfiguration -> opening config page');
  PALETTE = watchIsBW() ? PALETTE_BW : PALETTE_COLOR;
  var opened = false;
  function open() {
    if (opened) return;
    opened = true;
    s_config_opener = null;
    Pebble.openURL('data:text/html;charset=utf-8,' +
        encodeURIComponent(buildConfigHtml(s_settings)));
  }
  s_config_opener = open;
  try {
    Pebble.sendAppMessage({ GET_SETTINGS: 1 }, function () {},
        function () { open(); });
  } catch (err) {
    open();
  }
  setTimeout(open, 700);
});

Pebble.addEventListener('webviewclosed', function (e) {
  if (e && e.response) {
    try {
      var settings = JSON.parse(decodeURIComponent(e.response));
      if (VALID_INTERVALS.indexOf(settings.interval) < 0) return;
      var upd = {
        SETTINGS: settings.interval,
        BORDER: settings.border ? 1 : 0,
        SEEDMODE: settings.seedmode ? 1 : 0,
        BGCOLOR: c8v(settings.bgcolor, s_settings.bgcolor),
        FGCOLOR: c8v(settings.fgcolor, s_settings.fgcolor),
        TEXTCOLOR: c8v(settings.textcolor, s_settings.textcolor),
        LINEWIDTH: lwv(settings.lw, s_settings.lw),
        FLICK: settings.flick ? 1 : 0,
        SHOWSTATS: settings.showstats ? 1 : 0,
        VERTICAL: settings.vertical ? 1 : 0,
        SOUND: sndv(settings.sound, s_settings.sound),
      };
      cacheSettings(upd);
      console.log('settings: interval=' + s_settings.interval +
          ' border=' + s_settings.border + ' seedmode=' + s_settings.seedmode +
          ' bg=' + s_settings.bgcolor + ' fish=' + s_settings.fgcolor +
          ' text=' + s_settings.textcolor + ' lw=' + s_settings.lw +
          ' flick=' + s_settings.flick + ' sound=' + s_settings.sound);
      Pebble.sendAppMessage(upd,
          function () { console.log('settings sent'); },
          function (err) { console.log('settings send failed: ' + JSON.stringify(err)); });
    } catch (err) {
      console.log('config parse error: ' + err);
    }
  }
});

Pebble.addEventListener('ready', function () {
  console.log('Gyotaku pkjs ready');
});
