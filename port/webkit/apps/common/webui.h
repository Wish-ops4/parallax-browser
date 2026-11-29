/* The look the browser's own pages share: Settings, Downloads (dlm.c),
 * Gamepad mode, Update and the link server's pages (ps5browser.c). String
 * literals only, no % (some go into printf formats).
 *
 * PS5WK_UI_CSS: the palette (Parallax's violet, light by day and dark at
 * night on a phone or computer, dark on the TV), type, cards, buttons,
 * inputs, focus rings, the app bar. A page adds its own layout after it.
 * The TV (html.tv: parallax:// pages and 127.0.0.1, set by each page's
 * first script) keeps rem sizes that grow with the screen and a thick
 * focus ring for the controller.
 *
 * PS5WK_UI_NAV_JS: defines ps5Nav(current), which puts the app bar first
 * in <body> on a phone or computer (never on the TV, whose pages have the
 * controller and Back): the logo, then Send link, Downloads (torrents
 * too) and Settings ("send", "dlm", "settings"). Across the top from
 * 720px; under that the tabs are a bar at the bottom of the screen, within
 * thumb reach. Another device signs in once (the link server's sign-in
 * page, a cookie): the pages don't carry the PIN.
 *
 * ps5SignedOut(reply): a 403 for the PIN (it changed, so this device's
 * cookie no longer counts): the page loads again, which signs in. TRUE
 * then. Not on the TV, whose pages need no PIN. */
#ifndef PS5WK_WEBUI_H
#define PS5WK_WEBUI_H

#define PS5WK_UI_CSS \
    ":root{color-scheme:light dark;--bg:#f7f5ff;--bg2:#efebff;--fg:#14113d;--muted:#5a5584;--card:#fff;--line:#dcd6f7;--accent:#6d0efd;" \
    "--tint:rgba(109,14,253,.1);--on:#fff;--warn:#a04b00;--ok:#0a7d4f;--focus:#d10aa6;--navh:0px}\n" \
    "@media(prefers-color-scheme:dark){:root{--bg:#07061f;--bg2:#0d0b2b;--fg:#f4f2ff;--muted:#b9b5e0;--card:#110f35;--line:#2b2766;" \
    "--accent:#a77bff;--tint:rgba(167,123,255,.16);--on:#01001a;--warn:#ffb648;--ok:#5be3a7;--focus:#ff5cd6}}\n" \
    ":root.tv{color-scheme:dark;--bg:#07061f;--bg2:#0d0b2b;--fg:#f4f2ff;--muted:#b9b5e0;--card:#110f35;--line:#2b2766;--accent:#a77bff;" \
    "--tint:rgba(167,123,255,.16);--on:#01001a;--warn:#ffb648;--ok:#5be3a7;--focus:#ff5cd6;font-size:clamp(16px,1.25vw,26px)}\n" \
    "*{box-sizing:border-box}[hidden]{display:none!important}\n" \
    "html{-webkit-text-size-adjust:100%;scrollbar-color:var(--line) transparent;accent-color:var(--accent)}\n" \
    "body{margin:0;background:var(--bg);color:var(--fg);font:1rem/1.45 -apple-system,system-ui,\"Segoe UI\",\"Noto Sans\",sans-serif}\n" \
    "::selection{background:var(--accent);color:var(--on)}\n" \
    "main{max-width:64rem;margin:0 auto;padding:1.2rem max(16px,env(safe-area-inset-right)) 3rem max(16px,env(safe-area-inset-left))}\n" \
    "main>header{display:flex;align-items:center;gap:.8rem;flex-wrap:wrap;margin-bottom:.9rem}\n" \
    "main>header img{width:2.6rem;height:2.6rem;margin:-.2rem}\n" \
    "h1{font-size:1.6rem;line-height:1.2;letter-spacing:-.01em;margin:0;flex:1;text-wrap:balance}\n" \
    "h1 span{display:block;font-size:.8rem;font-weight:600;color:var(--muted);letter-spacing:.02em}\n" \
    "h2{font-size:1.05rem;font-weight:650;margin:1.7rem 0 .45rem;text-wrap:balance}\n" \
    "a{color:var(--accent);text-underline-offset:.18em}\n" \
    "code{overflow-wrap:anywhere;font:.92em/1.4 ui-monospace,\"SF Mono\",Menlo,monospace}\n" \
    ".card,.panel{background:var(--card);border:1px solid var(--line);border-radius:.8rem}\n" \
    ".card{padding:.9rem 1rem;margin:.6rem 0}.card>:first-child{margin-top:0}.card>:last-child{margin-bottom:0}\n" \
    ".name{font-weight:600;overflow-wrap:anywhere}\n" \
    ".help,.sub,.note{color:var(--muted);font-size:.92rem;overflow-wrap:anywhere}\n" \
    ".warn{color:var(--warn)}.ok{color:var(--ok)}.empty{color:var(--muted)}\n" \
    ".badge,.tag{font-size:.78rem;padding:.05rem .5rem;border-radius:1rem;border:1px solid var(--line);color:var(--muted);white-space:nowrap}\n" \
    ".tag{font-weight:700;border-radius:.3rem;padding:.1rem .4rem}\n" \
    "button,input,select,textarea{font:inherit;color:inherit}\n" \
    "button,label.file,a.btn{display:inline-flex;align-items:center;justify-content:center;gap:.4rem;min-height:2.5rem;padding:.4rem .95rem;" \
    "border-radius:.6rem;border:2px solid var(--line);background:transparent;cursor:pointer;text-align:center;" \
    "transition:background-color .15s,border-color .15s,color .15s}\n" \
    "a.btn{color:var(--fg);text-decoration:none}\n" \
    "@media(hover:hover){button:not(:disabled):hover,label.file:hover,a.btn:hover{border-color:var(--accent)}}\n" \
    "button.primary,button[aria-pressed=true]{background:var(--accent);border-color:var(--accent);color:var(--on);font-weight:600}\n" \
    "button.on{border-color:var(--accent);background:var(--tint)}\n" \
    "button.danger{border-color:var(--warn);color:var(--warn)}\n" \
    "button.armed{background:var(--warn);border-color:var(--warn);color:var(--on)}\n" \
    "button:disabled{opacity:.5;cursor:default}\n" \
    "label.file input{display:none}\n" \
    "input,select,textarea{min-height:2.5rem;padding:.4rem .8rem;border:2px solid var(--line);border-radius:.6rem;background:var(--bg);" \
    "caret-color:var(--accent);min-width:0}\n" \
    "input::placeholder,textarea::placeholder{color:var(--muted);opacity:1}\n" \
    ":focus-visible{outline:3px solid var(--focus);outline-offset:2px}\n" \
    ".tv button:focus,.tv a.btn:focus,.tv input:focus,.tv select:focus,.tv a:focus{outline:5px solid var(--focus);outline-offset:3px}\n" \
    "@media(pointer:coarse){button,label.file,a.btn,input,select{min-height:2.75rem}}\n" \
    ".seg{display:flex;flex-wrap:wrap;align-items:center;gap:.45rem;max-width:100%}.seg:empty{display:none}\n" \
    ".bar{height:.55rem;border-radius:.3rem;background:var(--line);overflow:hidden;margin:.45rem 0}\n" \
    ".bar div{height:100%;background:linear-gradient(90deg,#6d0efd,#d10aa6)}\n" \
    "#notice{position:sticky;top:var(--navh);z-index:2;background:var(--accent);color:var(--on);padding:.5rem 1rem;border-radius:.6rem;margin:.4rem 0}\n" \
    ".num{font-variant-numeric:tabular-nums}\n" \
    ".appnav{position:relative;z-index:5;background:var(--bg2);border-bottom:1px solid var(--line)}\n" \
    ".appnav>div{max-width:64rem;margin:0 auto;padding:0 max(16px,env(safe-area-inset-right)) 0 max(16px,env(safe-area-inset-left));" \
    "display:flex;align-items:center;gap:1rem;min-height:3.25rem}\n" \
    ".appbrand{display:flex;align-items:center;gap:.55rem;color:var(--fg);font-weight:700;letter-spacing:-.01em;text-decoration:none;margin-right:auto}\n" \
    ".appbrand img{width:2rem;height:2rem;margin:-.25rem}\n" \
    ".apptabs{display:flex;gap:.25rem}\n" \
    ".apptabs a{display:flex;align-items:center;gap:.45rem;min-height:2.4rem;padding:.35rem .8rem;border-radius:.6rem;color:var(--muted);" \
    "font-weight:600;font-size:.95rem;text-decoration:none;transition:background-color .15s,color .15s}\n" \
    ".apptabs svg{width:1.2rem;height:1.2rem;flex:none;fill:none;stroke:currentColor;stroke-width:1.8;stroke-linecap:round;stroke-linejoin:round}\n" \
    "@media(hover:hover){.apptabs a:hover{color:var(--fg);background:var(--tint)}}\n" \
    ".apptabs a[aria-current=page]{color:var(--accent);background:var(--tint)}\n" \
    ".nav h1 span,.nav main>header>img{display:none}\n" \
    "@media(max-width:719px){\n" \
    ".appnav>div{min-height:3rem}\n" \
    ".apptabs{position:fixed;left:0;right:0;bottom:0;z-index:5;gap:0;background:var(--bg2);border-top:1px solid var(--line);" \
    "padding:0 env(safe-area-inset-right) env(safe-area-inset-bottom) env(safe-area-inset-left)}\n" \
    ".apptabs a{flex:1 1 0;min-width:0;flex-direction:column;gap:.15rem;min-height:3.6rem;padding:.45rem .2rem .4rem;border-radius:0;" \
    "font-size:.72rem;font-weight:600;position:relative;background:none!important}\n" \
    ".apptabs a[aria-current=page]::before{content:\"\";position:absolute;top:-1px;left:28%;right:28%;height:3px;border-radius:0 0 3px 3px;background:var(--accent)}\n" \
    ".apptabs svg{width:1.45rem;height:1.45rem}\n" \
    ".nav body{padding-bottom:calc(3.6rem + env(safe-area-inset-bottom))}\n" \
    "}\n" \
    "@media(prefers-reduced-motion:reduce){*{transition:none!important;animation:none!important}}\n" \
    "@media print{.appnav{display:none}}\n"

#define PS5WK_UI_NAV_JS \
    "function ps5Nav(current){\n" \
    "  var d=document.documentElement;if(d.classList.contains('tv'))return;d.classList.add('nav');\n" \
    "  var icons={send:'<path d=\"M21 3 10.5 13.5\"/><path d=\"M21 3l-6.5 18-4-7.5L3 9.5z\"/>',\n" \
    "    dlm:'<path d=\"M12 3.5v11\"/><path d=\"m7 10 5 5 5-5\"/><path d=\"M4.5 19.5h15\"/>',\n" \
    "    settings:'<path d=\"M4 7h9M17 7h3M4 17h3M11 17h9\"/><circle cx=\"15\" cy=\"7\" r=\"2\"/><circle cx=\"9\" cy=\"17\" r=\"2\"/>'};\n" \
    "  var tabs=[['send','/','Send link'],['dlm','/dlm','Downloads'],['settings','/settings','Settings']];\n" \
    "  var nav=document.createElement('nav');nav.className='appnav';nav.setAttribute('aria-label','Parallax');\n" \
    "  var h='<div><a class=\"appbrand\" href=\"/\"><img src=\"/logo.png\" alt=\"\" onerror=\"this.remove()\">Parallax</a><div class=\"apptabs\">';\n" \
    "  tabs.forEach(function(t){h+='<a href=\"'+t[1]+'\" data-path=\"'+t[1]+'\"'+(t[0]==current?' aria-current=\"page\"':'')+'><svg viewBox=\"0 0 24 24\" aria-hidden=\"true\">'+icons[t[0]]+'</svg>'+t[2]+'</a>'});\n" \
    "  nav.innerHTML=h+'</div></div>';document.body.insertBefore(nav,document.body.firstChild);\n" \
    "}\n" \
    "function ps5SignedOut(j){if(!j||j.error!='wrong or missing PIN'||document.documentElement.classList.contains('tv'))return false;location.reload();return true}\n"

#endif
