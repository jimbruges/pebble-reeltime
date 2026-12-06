// ReelTime phone side: only the settings page. The fish are generated on
// the watch (src/c/fishgen); the watch is the source of truth for settings
// and sends them here when the page opens.
'use strict';

var VALID_INTERVALS = [60, 3600, 43200];

// ---- settings (phone cache; watch is source of truth) ------------------

var s_settings = {
  interval: 3600, border: 0, seedmode: 1,
  bgcolor: 255, fgcolor: 192, textcolor: 192, lw: 1, flick: 1, showstats: 1, vertical: 0,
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

function buildConfigHtml(s) {
  return [
    '<!DOCTYPE html><html><head><meta charset="utf-8">',
    '<meta name="viewport" content="width=device-width, initial-scale=1">',
    '<title>ReelTime Settings</title><style>',
    'body{font-family:-apple-system,Helvetica,Arial,sans-serif;margin:0;padding:24px;background:#111;color:#eee}',
    'h1{font-size:20px;margin:0 0 4px}p.sub{color:#999;margin:0 0 20px;font-size:13px}',
    '.opt{display:block;border:1px solid #333;border-radius:10px;padding:14px 16px;margin-bottom:10px;cursor:pointer}',
    '.opt input{margin-right:10px;transform:scale(1.2)}',
    '.opt small{display:block;color:#999;margin-left:26px;margin-top:4px;font-size:12px}',
    '.chk{display:block;border:1px solid #333;border-radius:10px;padding:14px 16px;margin-bottom:10px;cursor:pointer}',
    '.chk input{margin-right:10px;transform:scale(1.2)}',
    '.chk small{display:block;color:#999;margin-left:26px;margin-top:4px;font-size:12px}',
    '.crow{border:1px solid #333;border-radius:10px;padding:12px 14px;margin-bottom:10px}',
    '.crow span{display:block;color:#999;font-size:13px;margin-bottom:8px}',
    '.seg{display:flex;gap:8px}',
    '.sg{flex:1;text-align:center;padding:10px 0;border:1px solid #333;border-radius:8px;cursor:pointer;color:#ccc}',
    '.sg.on{background:#2ecc71;color:#041;border-color:#2ecc71}',
    '.srow{display:flex;flex-wrap:wrap;gap:8px}',
    '.sw{width:30px;height:30px;border-radius:8px;cursor:pointer}',
    '.sw.sel{outline:3px solid #2ecc71;outline-offset:2px}',
    'button{width:100%;padding:14px;font-size:16px;border:0;border-radius:10px;background:#2ecc71;color:#041;border:none;font-weight:bold;margin-top:10px}',
    'button.alt{background:#444;color:#eee;font-weight:normal}',
    '</style></head><body>',
    '<h1>&#x1F41F; ReelTime</h1>',
    '<p class="sub">How often should a new fish be drawn?</p>',
    '<label class="opt"><input type="radio" name="iv" value="60"' +
        (s.interval === 60 ? ' checked' : '') +
        '>Every minute<small>A new fish every 60 seconds &mdash; rapid switching</small></label>',
    '<label class="opt"><input type="radio" name="iv" value="3600"' +
        (s.interval === 3600 ? ' checked' : '') +
        '>Every hour<small>A new fish every 3600 seconds</small></label>',
    '<label class="opt"><input type="radio" name="iv" value="43200"' +
        (s.interval === 43200 ? ' checked' : '') +
        '>Every 12 hours<small>A new fish twice a day</small></label>',
    '<label class="chk"><input type="checkbox" id="bd"' + (s.border ? ' checked' : '') +
        '> Draw a border around the fish<small>Borderless mode lets the fish fill the whole screen</small></label>',
    '<label class="chk"><input type="checkbox" id="tsm"' + (s.seedmode ? ' checked' : '') +
        '> Seed fish with time &amp; date<small>Seeded from the exact date and time, so each hour (or minute) and each day gets its own fish. No Latin name — the fish gets the extra space</small></label>',
    '<label class="chk"><input type="checkbox" id="vrt"' + (s.vertical ? ' checked' : '') +
        '> Draw the fish vertically<small>The fish swims upwards; the time and date move to a column on the right. In time-seeded mode the fish is also drawn bigger</small></label>',
    '<label class="chk"><input type="checkbox" id="flk"' + (s.flick ? ' checked' : '') +
        '> Flick to draw a new fish<small>Flick your wrist to draw a new random fish. It stays until the next interval starts</small></label>',
    '<label class="chk"><input type="checkbox" id="sst"' + (s.showstats ? ' checked' : '') +
        '> Show how each fish was made<small>Body type, drawing time, line count and memory, in the corner while a new fish is drawn</small></label>',
    '<p class="sub">Colours</p>',
    '<div class="crow"><span>Line thickness</span><div class="seg" id="lwseg">',
    '<b class="sg' + (s.lw === 1 ? ' on' : '') + '" data-v="1" onclick="segpick(this)">Thin</b>',
    '<b class="sg' + (s.lw === 2 ? ' on' : '') + '" data-v="2" onclick="segpick(this)">Normal</b>',
    '<b class="sg' + (s.lw === 3 ? ' on' : '') + '" data-v="3" onclick="segpick(this)">Bold</b>',
    '</div></div>',
    '<div class="crow"><span>Background</span>' + swatches('bgs', s.bgcolor) + '</div>',
    '<div class="crow"><span>Fish</span>' + swatches('fgs', s.fgcolor) + '</div>',
    '<div class="crow"><span>Text</span>' + swatches('txs', s.textcolor) + '</div>',
    '<button class="alt" onclick="rand()">' +
        (PALETTE.length < 3 ? 'Random (invert)' : 'Random colours') + '</button>',
    '<button onclick="save()">Save</button>',
    '<script>',
    'var PALETTE=' + JSON.stringify(PALETTE) + ';',
    'function pick(el){var r=el.parentNode,k=r.getElementsByClassName("sw");',
    'for(var i=0;i<k.length;i++)k[i].className="sw";el.className="sw sel";}',
    'function segpick(el){var k=el.parentNode.getElementsByClassName("sg");',
    'for(var i=0;i<k.length;i++)k[i].className="sg";el.className="sg on";}',
    'function pickv(id,v){var r=document.getElementById(id),k=r.getElementsByClassName("sw");',
    'for(var i=0;i<k.length;i++)k[i].className=k[i].getAttribute("data-v")==String(v)?"sw sel":"sw";}',
    'function rand(){if(PALETTE.length<3){var b=Math.random()<0.5?0:1;',
    'pickv("bgs",PALETTE[b]);pickv("fgs",PALETTE[1-b]);pickv("txs",PALETTE[1-b]);return;}',
    'var out=[];while(out.length<3){var v=PALETTE[Math.floor(Math.random()*PALETTE.length)];',
    'if(out.indexOf(v)<0)out.push(v);}',
    'pickv("bgs",out[0]);pickv("fgs",out[1]);pickv("txs",out[2]);}',
    'function sel(id){var e=document.getElementById(id).getElementsByClassName("sel")[0];',
    'return e?parseInt(e.getAttribute("data-v"),10):192;}',
    'function save(){',
    'var v=document.querySelector("input[name=iv]:checked").value;',
    'var lw=document.querySelector("#lwseg .sg.on").getAttribute("data-v");',
    'var p={interval:parseInt(v,10),',
    'border:document.getElementById("bd").checked?1:0,',
    'seedmode:document.getElementById("tsm").checked?1:0,',
    'flick:document.getElementById("flk").checked?1:0,',
    'showstats:document.getElementById("sst").checked?1:0,',
    'vertical:document.getElementById("vrt").checked?1:0,',
    'lw:parseInt(lw,10),',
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
      };
      cacheSettings(upd);
      console.log('settings: interval=' + s_settings.interval +
          ' border=' + s_settings.border + ' seedmode=' + s_settings.seedmode +
          ' bg=' + s_settings.bgcolor + ' fish=' + s_settings.fgcolor +
          ' text=' + s_settings.textcolor + ' lw=' + s_settings.lw +
          ' flick=' + s_settings.flick);
      Pebble.sendAppMessage(upd,
          function () { console.log('settings sent'); },
          function (err) { console.log('settings send failed: ' + JSON.stringify(err)); });
    } catch (err) {
      console.log('config parse error: ' + err);
    }
  }
});

Pebble.addEventListener('ready', function () {
  console.log('ReelTime pkjs ready');
});
