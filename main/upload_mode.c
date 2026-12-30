/* Sticky: "Add games" mode.
 *
 * The Sticky starts its own Wi-Fi hotspot and a tiny web server. The screen
 * shows a QR code to join the hotspot, then a QR code to open the upload page.
 * Uploaded .gb/.gbc files are checked (size, header checksum)
 * and saved to /games/roms next to the existing games and saves.
 *
 * Runs only from the Home menu, never during play, and frees Wi-Fi again on
 * exit so gameplay keeps all of its memory.
 */
#include "snes_core.h"
#include "upload_mode.h"
#include "settings_ui.h"

#include <ctype.h>
#include <dirent.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_vfs_fat.h"
#include <sys/time.h>
#include <time.h>
#include <stdlib.h>
#include "esp_timer.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include "battery.h"
#include "fast_display.h"
#include "game_catalog.h"
#include "game_session.h"
#include "agnes.h"
#include "game_storage.h"
#include "input.h"
#include "menu.h"
#include "screen.h"
#include "screen_draw.h"
#include "sticky_touch.h"

#define ROM_DIR "/games/roms"
#define TMP_NAME "/upload.tmp"
#define CARD_DIR "/sdcard/roms"
#define AP_IP "192.168.4.1"
#define PAGE_URL "http://" AP_IP "/"
#define ROM_MIN (16u * 1024u)   /* small NES games are 24 KB */
#define ROM_MAX (4u * 1024u * 1024u + 512u)   /* SNES files may carry a 512-byte copier header */

static const char *TAG = "upload";

static esp_netif_t *ap_netif;
static httpd_handle_t server;
static TaskHandle_t dns_task;
static atomic_bool dns_stop;
static atomic_int stations;
static atomic_uint added_count;
static char added_title[24];
static char ssid[24], password[24];

static atomic_bool busy;
static atomic_bool ota_done;   /* new firmware written: the loop shows a notice and restarts */
static atomic_uint activity;

/* ---------- Web page ---------- */

static const char PAGE[] =
"<!doctype html><html><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>Sticky Boy</title><style>"
"body{font-family:system-ui,sans-serif;margin:0;padding:24px 18px;background:#f4f4f2;color:#111;max-width:520px;margin:auto}"
"h1{font-size:26px;margin:0 0 4px}p{color:#555;margin:0 0 20px}"
"label.btn{display:block;text-align:center;background:#111;color:#fff;border-radius:14px;padding:18px;font-size:20px;font-weight:600}"
"#f{display:none}"
"#w input,#w select{width:100%;box-sizing:border-box;font-size:17px;padding:12px;margin:6px 0;border:1px solid #ccc;border-radius:10px}"
"#w button{width:100%;font-size:17px;padding:12px;border:0;border-radius:10px;background:#111;color:#fff;margin-top:4px}"
"#w{margin-top:8px}a{color:#111}.f{background:#fff;border-radius:12px;padding:12px 14px;margin-top:12px}"
".n{font-weight:600;word-break:break-word}.s{font-size:14px;color:#555;margin-top:4px}"
".bar{height:8px;background:#e3e3e0;border-radius:4px;margin-top:8px;overflow:hidden}"
".bar i{display:block;height:100%;width:0;background:#111}.ok{color:#17803a}.err{color:#b3261e}"
"h2{font-size:16px;margin:28px 0 8px}"
".g{display:flex;align-items:center;gap:10px;background:#fff;border-radius:12px;padding:12px 14px;margin-top:8px}"
".g div{flex:1;min-width:0}.g a,.g button{font-size:14px;padding:8px 12px;border-radius:9px;border:1px solid #ccc;background:#fff;color:#111;text-decoration:none;white-space:nowrap}"
".g button{color:#b3261e;border-color:#e6b8b4}"
"#sp{font-size:14px;color:#555}"
".cv{background:#fff;border-radius:12px;padding:10px 14px;margin-top:4px}.cv button{font-size:14px;padding:8px 12px;border-radius:9px;border:1px solid #ccc;background:#fff}"
"label.sm{display:inline-block;margin-top:6px;padding:10px 14px;border:1px solid #ccc;border-radius:10px;background:#fff;font-size:15px}label.sm input{display:none}"
"</style></head><body>"
"<h1>Sticky Boy</h1><p>Add Game Boy, Game Boy Color, Game Gear, NES and Super Nintendo games (.gb, .gbc, .gg, .nes, .sfc) you own. Your saves stay as they are.</p>"
"<label class=btn>Choose games<input id=f type=file multiple></label>"
"<div id=q></div><h2>On your Sticky</h2><div id=sp></div><div class=bar><i id=sb></i></div><div id=l><p>Loading&hellip;</p></div><div id=sh></div><div id=w></div>"
"<script>"
"const q=document.getElementById('q'),l=document.getElementById('l');"
"function mb(b){return b>=1048576?(b/1048576).toFixed(1)+' MB':Math.max(1,Math.round(b/1024))+' KB'}"
"function esc(s){return s.replace(/[&<>\"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;'}[c]))}"
"function card(t){const h=document.createElement('h3');h.textContent=t;h.style.cssText='font-size:14px;margin:14px 0 2px;color:#555';l.appendChild(h)}"
"function list(){fetch('/list').then(r=>r.json()).then(d=>{"
"document.getElementById('sp').textContent='Sticky: '+mb(d.free)+' free of '+mb(d.total)+(d.card?' \u00b7 Memory card: '+mb(d.cfree)+' free of '+mb(d.ctotal)+'. New games go to the card.':'');"
"document.getElementById('sb').style.width=(d.card?100*(d.ctotal-d.cfree)/d.ctotal:100*(d.total-d.free)/d.total)+'%';"
"l.innerHTML='';if(!d.games.length){l.innerHTML='<p>No games yet</p>';return}"
"[[0,'On the Sticky'],[1,'On the memory card']].forEach(([c,t])=>{const gs=d.games.filter(g=>g.c==c);if(!gs.length)return;if(d.card)card(t);"
"gs.forEach(g=>{const e=document.createElement('div');e.className='g';"
"const u=encodeURIComponent(g.f);"
"e.innerHTML='<div><div class=n>'+esc(g.n)+'</div><div class=s>'+mb(g.s)+(g.v?' &middot; has a save':'')+(g.k?' &middot; cover':'')+'</div></div>'"
"+(g.v?'<a href=\"/save?name='+u+'\">Save file</a>':'')+'<a href=# class=cb>Cover</a><button>Delete</button>';"
"e.querySelector('.cb').onclick=v=>{v.preventDefault();coverPanel(g,e)};"
"e.querySelector('button').onclick=()=>{if(!confirm('Delete '+g.n+' and its saves?'))return;"
"fetch('/delete?name='+u,{method:'POST'}).then(r=>r.json()).then(r=>{if(!r.ok)alert(r.error||'Could not delete');list()}).catch(()=>alert('Connection lost'))};"
"l.appendChild(e)})})}).catch(()=>{})}"
"function coverBase(f){f=f.replace(/^[12]\\//,'');return f.replace(/\\.(gbc|gb|gg|nes|sfc|smc)$/i,'')}"
"function coverSys(f){return /\\.(sfc|smc)$/i.test(f)?'Nintendo_-_Super_Nintendo_Entertainment_System':/\\.nes$/i.test(f)?'Nintendo_-_Nintendo_Entertainment_System':/\\.gg$/i.test(f)?'Sega_-_Game_Gear':/\\.gbc$/i.test(f)?'Nintendo_-_Game_Boy_Color':'Nintendo_-_Game_Boy'}"
"function dither(img){const c=document.createElement('canvas');c.width=c.height=192;const x=c.getContext('2d');x.fillStyle='#fff';x.fillRect(0,0,192,192);"
"const k=Math.min(192/img.width,192/img.height),w=img.width*k,h=img.height*k;x.drawImage(img,(192-w)/2,(192-h)/2,w,h);"
"const d=x.getImageData(0,0,192,192),p=d.data,g=new Float32Array(36864);for(let i=0;i<36864;i++)g[i]=0.299*p[4*i]+0.587*p[4*i+1]+0.114*p[4*i+2];"
"const out=new Uint8Array(4608);for(let y=0;y<192;y++)for(let X=0;X<192;X++){const i=y*192+X,o=g[i],n=o<128?0:255,e=o-n;"
"if(!n)out[y*24+(X>>3)]|=0x80>>(X&7);const v=n;p[4*i]=p[4*i+1]=p[4*i+2]=v;"
"if(X<191)g[i+1]+=e*7/16;if(y<191){if(X>0)g[i+191]+=e*3/16;g[i+192]+=e*5/16;if(X<191)g[i+193]+=e/16}}"
"x.putImageData(d,0,0);return{bits:out,canvas:c}}"
"function sendCover(g,img,box){const r=dither(img);r.canvas.style.cssText='width:96px;height:96px;image-rendering:pixelated;border:1px solid #ccc;margin-top:8px';"
"box.innerHTML='';box.appendChild(r.canvas);const s=document.createElement('div');s.className='s';s.textContent='Sending\\u2026';box.appendChild(s);"
"fetch('/cover?name='+encodeURIComponent(g.f),{method:'POST',body:r.bits}).then(x=>x.json()).then(x=>{s.className=x.ok?'s ok':'s err';s.textContent=x.ok?'Cover saved':(x.error||'Could not save')}).catch(()=>{s.className='s err';s.textContent='Connection lost'})}"
"function coverPanel(g,e){let box=e.nextSibling;if(box&&box.className=='cv'){box.remove();return}box=document.createElement('div');box.className='cv';"
"box.innerHTML='<button class=fo>Find online</button> <label class=sm>Choose picture<input type=file accept=\"image/*\"></label><div class=s></div>';e.after(box);"
"const msg=box.querySelector('.s');box.querySelector('input').onchange=ev=>{const f=ev.target.files[0];if(!f)return;const im=new Image();im.onload=()=>sendCover(g,im,box);im.src=URL.createObjectURL(f)};"
"box.querySelector('.fo').onclick=()=>{msg.textContent='Looking\\u2026';const im=new Image();im.crossOrigin='anonymous';"
"im.onload=()=>sendCover(g,im,box);im.onerror=()=>{msg.className='s err';msg.textContent='Not found online (or no internet). Choose a picture instead.'};"
"im.src='https://raw.githubusercontent.com/libretro-thumbnails/'+coverSys(g.f)+'/master/Named_Boxarts/'+encodeURIComponent(coverBase(g.f).replace(/[&*\\/:`<>?\\\\|]/g,'_'))+'.png'}}"
"function shots(){fetch('/shots').then(r=>r.json()).then(d=>{const e=document.getElementById('sh');if(!d.length){e.innerHTML='';return}"
"e.innerHTML='<h2>Screenshots</h2>'+d.map(s=>'<div class=g><div class=n>'+esc(s.n)+'</div><a href=\"/shot?f='+encodeURIComponent(s.f)+'\" download>Download</a></div>').join('')}).catch(()=>{})}"
"function send(file){return new Promise(done=>{"
"const d=document.createElement('div');d.className='f';"
"d.innerHTML='<div class=n></div><div class=bar><i></i></div><div class=s>Sending&hellip;</div>';"
"d.querySelector('.n').textContent=file.name;q.appendChild(d);"
"const bar=d.querySelector('i'),s=d.querySelector('.s');"
"const x=new XMLHttpRequest();x.open('POST','/upload?name='+encodeURIComponent(file.name));"
"x.upload.onprogress=e=>{if(e.lengthComputable)bar.style.width=(100*e.loaded/e.total)+'%'};"
"x.onload=()=>{let r={};try{r=JSON.parse(x.responseText)}catch(e){}"
"if(x.status==200&&r.ok){bar.style.width='100%';s.className='s ok';s.textContent='Added: '+r.title}"
"else{s.className='s err';s.textContent=r.error||'Upload failed'}done()};"
"x.onerror=()=>{s.className='s err';s.textContent='Connection lost. Is the Sticky still on Add games?';done()};"
"x.send(file)})}"
"document.getElementById('f').onchange=async e=>{for(const f of e.target.files)await send(f);e.target.value='';list()};"
"function msg(t){const m=document.getElementById('wm');if(m)m.textContent=t}"
"function save(s,p){fetch('/wifi',{method:'POST',body:new URLSearchParams({ssid:s,pass:p})}).then(r=>r.json()).then(r=>{msg(r.message||r.error);if(r.ok&&!s)wifi()}).catch(()=>msg('Could not save'))}"
"function wifi(){fetch('/wifi').then(r=>r.json()).then(w=>{const e=document.getElementById('w');"
"if(w.mode=='home'){e.innerHTML='<h2>Wi-Fi</h2><p>Using your home Wi-Fi <b>'+esc(w.saved)+'</b>. <a href=# id=fg>Forget</a></p><div id=wm class=s></div>';"
"document.getElementById('fg').onclick=v=>{v.preventDefault();save('','')};return}"
"e.innerHTML='<h2>Make next time one step</h2><p>Let the Sticky join your home Wi-Fi. Next time you scan one code and your phone stays online.</p>'"
"+(w.failed?'<p class=err>Could not join '+esc(w.saved)+'. Check the password.</p>':'')"
"+'<input id=ws list=nl placeholder=\"Home Wi-Fi name\" value=\"'+esc(w.saved||w.networks[0]||'')+'\"><datalist id=nl>'+w.networks.map(n=>'<option value=\"'+esc(n)+'\">').join('')+'</datalist>'"
"+'<input id=wp type=password placeholder=\"Wi-Fi password\"><button id=wb>Save home Wi-Fi</button><div id=wm class=s></div>';"
"document.getElementById('wb').onclick=()=>save(document.getElementById('ws').value,document.getElementById('wp').value)}).catch(()=>{})}"
"list();wifi();shots();fetch('/time?t='+Math.floor(Date.now()/1000),{method:'POST'}).catch(()=>{});"
"</script></body></html>";

/* Firmware page (SETTINGS > UPDATE FIRMWARE). */
static const char FW_PAGE[] =
"<!doctype html><html><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>Sticky Boy firmware</title><style>"
"body{font-family:system-ui,sans-serif;margin:0;padding:24px 18px;background:#f4f4f2;color:#111;max-width:520px;margin:auto}"
"h1{font-size:26px;margin:0 0 4px}p{color:#555;margin:0 0 20px}"
"label.btn{display:block;text-align:center;background:#111;color:#fff;border-radius:14px;padding:18px;font-size:20px;font-weight:600}"
"label.btn input{display:none}.f{background:#fff;border-radius:12px;padding:14px;margin-top:16px}"
".v{font-weight:600}.s{font-size:14px;color:#555;margin-top:6px}.ok{color:#17803a}.err{color:#b3261e}"
".bar{height:8px;background:#e3e3e0;border-radius:4px;margin-top:10px;overflow:hidden}.bar i{display:block;height:100%;width:0;background:#111}"
"</style></head><body>"
"<h1>Update firmware</h1><p>Install a new Sticky Boy version (sticky_boy.bin). Games, saves and settings are kept. "
"If the new version does not start, the Sticky goes back to this one.</p>"
"<div class=f><div class=s>Installed now</div><div class=v id=ver>&hellip;</div></div>"
"<div style=margin-top:18px><label class=btn>Choose firmware file<input id=f type=file accept='.bin'></label></div>"
"<div class=f id=st style=display:none><div class=v id=fn></div><div class=bar><i id=b></i></div><div class=s id=m></div></div>"
"<script>"
"fetch('/version').then(r=>r.json()).then(v=>{document.getElementById('ver').textContent=v.version}).catch(()=>{});"
"document.getElementById('f').onchange=e=>{const f=e.target.files[0];if(!f)return;"
"if(!confirm('Install '+f.name+'? The Sticky restarts when done.')){e.target.value='';return}"
"document.getElementById('st').style.display='block';document.getElementById('fn').textContent=f.name;"
"const b=document.getElementById('b'),m=document.getElementById('m');m.className='s';m.textContent='Sending\u2026';"
"const x=new XMLHttpRequest();x.open('POST','/ota');"
"x.upload.onprogress=p=>{if(p.lengthComputable){b.style.width=(100*p.loaded/p.total)+'%';m.textContent='Sending '+Math.round(100*p.loaded/p.total)+'%'}};"
"x.onload=()=>{let r={};try{r=JSON.parse(x.responseText)}catch(e){}"
"if(x.status==200&&r.ok){b.style.width='100%';m.className='s ok';m.textContent='Installed. The Sticky is restarting into the new version.'}"
"else{m.className='s err';m.textContent=r.error||'Update failed. The current version is unchanged.'}};"
"x.onerror=()=>{m.className='s err';m.textContent='Connection lost. The current version is unchanged.'};x.send(f)};"
"fetch('/time?t='+Math.floor(Date.now()/1000),{method:'POST'}).catch(()=>{});"
"</script></body></html>";

static bool firmware_mode;   /* true: SETTINGS > UPDATE FIRMWARE, false: ADD GAMES */

/* ---------- Helpers ---------- */

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; ++s, ++o) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = {s[1], s[2], 0};
            *o = (char)strtol(h, NULL, 16);
            s += 2;
        } else if (*s == '+') *o = ' ';
        else *o = *s;
    }
    *o = 0;
}

static bool has_rom_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && dot != name && (!strcasecmp(dot, ".gb") || !strcasecmp(dot, ".gbc") || !strcasecmp(dot, ".gg") || !strcasecmp(dot, ".nes") ||
                                  !strcasecmp(dot, ".sfc") || !strcasecmp(dot, ".smc"));
}

/* Keep the user's file name, but only characters FAT and the menu font accept. */
static bool clean_name(const char *in, char *out, size_t out_len)
{
    const char *base = in;
    for (const char *p = in; *p; ++p) if (*p == '/' || *p == '\\') base = p + 1;
    size_t n = 0;
    for (const char *p = base; *p && n + 1 < out_len; ++p) {
        unsigned char c = (unsigned char)*p;
        out[n++] = (c < 32 || c > 126 || strchr("\"*:<>?|", c)) ? '_' : (char)c;
    }
    out[n] = 0;
    while (n && out[n - 1] == ' ') out[--n] = 0;
    return n > 0 && out[0] != '.' && n <= 200 && has_rom_extension(out);
}

static esp_err_t send_json_error(httpd_req_t *req, const char *status, const char *message)
{
    char body[160];
    snprintf(body, sizeof body, "{\"ok\":false,\"error\":\"%s\"}", message);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

/* ---------- HTTP handlers ---------- */

static esp_err_t page_get(httpd_req_t *req)
{
    atomic_fetch_add(&activity, 1);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (firmware_mode) return httpd_resp_send(req, FW_PAGE, sizeof(FW_PAGE) - 1);
    return httpd_resp_send(req, PAGE, sizeof(PAGE) - 1);
}

/* JSON string with quotes, escaping what JSON needs. */
static size_t json_quote(char *out, size_t cap, const char *s)
{
    size_t n = 0;
    if (cap < 3) return 0;
    out[n++] = '"';
    for (; *s && n + 4 < cap; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { out[n++] = '\\'; out[n++] = (char)c; }
        else if (c >= 32 && c < 127) out[n++] = (char)c;
    }
    out[n++] = '"'; out[n] = 0;
    return n;
}

/* Name from the query string: "file.gb" (Sticky) or "1/file.gb" / "2/file.gb"
 * (memory card root / roms folder). Checked to be a game that exists. */
static bool query_game(httpd_req_t *req, game_entry_t *entry, char rom[GAME_PATH_BYTES],
                       char save[GAME_PATH_BYTES])
{
    char query[600], raw[GAME_NAME_BYTES];
    if (httpd_req_get_url_query_str(req, query, sizeof query) != ESP_OK ||
        httpd_query_key_value(query, "name", raw, sizeof raw) != ESP_OK) return false;
    url_decode(raw);
    char mark = 0;
    const char *name = raw;
    if ((raw[0] == '1' || raw[0] == '2') && raw[1] == '/') { mark = (char)(raw[0] - '0'); name = raw + 2; }
    if (!name[0] || name[0] == '.' || strchr(name, '/') || strchr(name, '\\') ||
        !has_rom_extension(name)) return false;
    memset(entry, 0, sizeof *entry);
    if (mark) { const size_t k = strnlen(name, sizeof entry->name - 2); entry->name[0] = mark; memcpy(entry->name + 1, name, k); entry->name[k + 1] = 0; }
    else snprintf(entry->name, sizeof entry->name, "%s", name);
    if (mark && !game_storage_card_present()) return false;
    if (!game_storage_paths(entry, rom, save)) return false;
    struct stat st;
    return stat(rom, &st) == 0;
}

/* One folder's games as JSON objects; prefix "" / "1/" / "2/" goes in front of the file name. */
static void list_dir(httpd_req_t *req, const char *dir, char mark, bool *first)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char item[700];
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.' || !has_rom_extension(e->d_name)) continue;
        game_entry_t entry = {0};
        if (mark) { const size_t k = strnlen(e->d_name, sizeof entry.name - 2); entry.name[0] = mark; memcpy(entry.name + 1, e->d_name, k); entry.name[k + 1] = 0; }
        else snprintf(entry.name, sizeof entry.name, "%s", e->d_name);
        char rom[GAME_PATH_BYTES], save[GAME_PATH_BYTES], nice[64], file[GAME_NAME_BYTES + 4];
        if (!game_storage_paths(&entry, rom, save)) continue;
        struct stat rs = {0}, ss = {0};
        if (stat(rom, &rs) != 0 || !S_ISREG(rs.st_mode)) continue;
        const bool has_save = stat(save, &ss) == 0 && ss.st_size > 0;
        game_session_display_name(e->d_name, nice, sizeof nice);
        snprintf(file, sizeof file, "%s%s", mark ? (mark == 1 ? "1/" : "2/") : "", e->d_name);
        size_t n = 0;
        if (!*first) item[n++] = ',';
        n += (size_t)snprintf(item + n, sizeof item - n, "{\"f\":");
        n += json_quote(item + n, sizeof item - n, file);
        n += (size_t)snprintf(item + n, sizeof item - n, ",\"n\":");
        n += json_quote(item + n, sizeof item - n, nice);
        char cov[GAME_PATH_BYTES + 16];
        struct stat cs;
        const bool has_cover = game_storage_cover_path(entry.name, cov, sizeof cov) && stat(cov, &cs) == 0;
        snprintf(item + n, sizeof item - n, ",\"s\":%ld,\"v\":%ld,\"c\":%d,\"k\":%d}",
                 (long)rs.st_size, has_save ? (long)ss.st_size : 0L, mark ? 1 : 0, has_cover);
        httpd_resp_sendstr_chunk(req, item);
        *first = false;
    }
    closedir(d);
}

static esp_err_t list_get(httpd_req_t *req)
{
    atomic_fetch_add(&activity, 1);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    uint64_t fs_total = 0, fs_free = 0, c_total = 0, c_free = 0;
    (void)esp_vfs_fat_info(game_storage_root(), &fs_total, &fs_free);
    const bool card = game_storage_card_present();
    if (card) (void)esp_vfs_fat_info(game_storage_card_root(), &c_total, &c_free);
    char head[160];
    snprintf(head, sizeof head, "{\"free\":%llu,\"total\":%llu,\"card\":%d,\"cfree\":%llu,\"ctotal\":%llu,\"games\":[",
             (unsigned long long)fs_free, (unsigned long long)fs_total, card,
             (unsigned long long)c_free, (unsigned long long)c_total);
    httpd_resp_sendstr_chunk(req, head);
    bool first = true;
    list_dir(req, ROM_DIR, 0, &first);
    if (card) {
        list_dir(req, CARD_DIR, 2, &first);
        list_dir(req, "/sdcard", 1, &first);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t delete_post(httpd_req_t *req)
{
    game_entry_t entry;
    char rom[GAME_PATH_BYTES], save[GAME_PATH_BYTES];
    atomic_fetch_add(&activity, 1);
    if (!query_game(req, &entry, rom, save))
        return send_json_error(req, "404 Not Found", "That game is not on your Sticky");
    if (game_storage_delete(&entry) != ESP_OK)
        return send_json_error(req, "500 Internal Server Error", "Could not delete the game");
    ESP_LOGI(TAG, "UPLOAD_DELETED,name,%s", entry.name);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* Cover picture from the phone: 192x192 1-bit, already dithered by the page. */
static esp_err_t cover_post(httpd_req_t *req)
{
    game_entry_t entry;
    char rom[GAME_PATH_BYTES], save[GAME_PATH_BYTES], path[GAME_PATH_BYTES + 16];
    atomic_fetch_add(&activity, 1);
    if (!query_game(req, &entry, rom, save) || !game_storage_cover_path(entry.name, path, sizeof path))
        return send_json_error(req, "404 Not Found", "That game is not on your Sticky");
    if (req->content_len != COVER_BYTES) return send_json_error(req, "400 Bad Request", "Wrong picture size");
    uint8_t *bits = heap_caps_malloc(COVER_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    size_t got = 0;
    while (bits && got < COVER_BYTES) {
        const int r = httpd_req_recv(req, (char *)bits + got, COVER_BYTES - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    bool ok = bits && got == COVER_BYTES;
    if (ok) {
        FILE *f = fopen(path, "wb");
        ok = f && fwrite(bits, 1, COVER_BYTES, f) == COVER_BYTES;
        if (f && fclose(f) != 0) ok = false;
    }
    heap_caps_free(bits);
    ESP_LOGI(TAG, "UPLOAD_COVER,%s,ok,%d", path, ok);
    if (!ok) return send_json_error(req, "500 Internal Server Error", "Could not save the cover");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* Screenshots: card folder (prefix "c/") and the Sticky's own folder ("s/"). */
static esp_err_t shots_get(httpd_req_t *req)
{
    atomic_fetch_add(&activity, 1);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, "[");
    bool first = true;
    static const char *const dirs[] = {"/sdcard/screenshots", "/games/shots"};
    for (int d = 0; d < 2; ++d) {
        if (d == 0 && !game_storage_card_present()) continue;
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir))) {
            const char *dot = strrchr(e->d_name, '.');
            if (e->d_name[0] == '.' || !dot || strcasecmp(dot, ".bmp")) continue;
            char item[600], f[300];
            snprintf(f, sizeof f, "%s/%s", d == 0 ? "c" : "s", e->d_name);
            size_t n = 0;
            if (!first) item[n++] = ',';
            n += (size_t)snprintf(item + n, sizeof item - n, "{\"f\":");
            n += json_quote(item + n, sizeof item - n, f);
            n += (size_t)snprintf(item + n, sizeof item - n, ",\"n\":");
            n += json_quote(item + n, sizeof item - n, e->d_name);
            snprintf(item + n, sizeof item - n, "}");
            httpd_resp_sendstr_chunk(req, item);
            first = false;
        }
        closedir(dir);
    }
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t shot_get(httpd_req_t *req)
{
    char query[400], raw[300], path[340];
    atomic_fetch_add(&activity, 1);
    if (httpd_req_get_url_query_str(req, query, sizeof query) != ESP_OK ||
        httpd_query_key_value(query, "f", raw, sizeof raw) != ESP_OK)
        return send_json_error(req, "400 Bad Request", "Missing name");
    url_decode(raw);
    const char *name = raw + 2;
    if ((raw[0] != 'c' && raw[0] != 's') || raw[1] != '/' || !name[0] || name[0] == '.' ||
        strchr(name, '/') || strchr(name, '\\'))
        return send_json_error(req, "400 Bad Request", "Bad name");
    snprintf(path, sizeof path, "%s/%s", raw[0] == 'c' ? "/sdcard/screenshots" : "/games/shots", name);
    FILE *f = fopen(path, "rb");
    if (!f) return send_json_error(req, "404 Not Found", "Screenshot not found");
    char header[340];
    snprintf(header, sizeof header, "attachment; filename=\"%s\"", name);
    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Content-Disposition", header);
    char buf[2048]; size_t r; esp_err_t err = ESP_OK;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0)
        if ((err = httpd_resp_send_chunk(req, buf, (ssize_t)r)) != ESP_OK) break;
    fclose(f);
    if (err != ESP_OK) return err;
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* Firmware version shown on the page: build date + first 8 hex of the ELF hash. */
static void version_text(char *out, size_t n)
{
    const esp_app_desc_t *d = esp_app_get_description();
    char sha[12] = {0};
    esp_app_get_elf_sha256(sha, 9);
    snprintf(out, n, "%s %.5s (%s)", d->date, d->time, sha);
}

static esp_err_t version_get(httpd_req_t *req)
{
    char v[64], body[160];
    version_text(v, sizeof v);
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    snprintf(body, sizeof body, "{\"version\":\"%s\",\"max\":%u}", v, next ? (unsigned)next->size : 0u);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, body);
}

/* Firmware update: the page posts sticky_boy.bin; it goes into the spare app
 * slot, is checked, and becomes the next boot. If it then fails to start, the
 * bootloader goes back to the current firmware. */
static esp_err_t ota_post(httpd_req_t *req)
{
    if (!firmware_mode) return send_json_error(req, "403 Forbidden", "Use SETTINGS > UPDATE FIRMWARE on the Sticky");
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    const size_t total = req->content_len;
    if (!slot) return send_json_error(req, "500 Internal Server Error", "No space for updates on this Sticky");
    if (total < 64 * 1024 || total > slot->size)
        return send_json_error(req, "400 Bad Request", "That is not a Sticky Boy firmware file");
    atomic_store(&busy, true);
    atomic_fetch_add(&activity, 1);
    esp_ota_handle_t ota = 0;
    esp_err_t err = esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    uint8_t *buf = err == ESP_OK ? heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    size_t got = 0;
    bool ok = err == ESP_OK && buf;
    while (ok && got < total) {
        const size_t want = total - got < 4096 ? total - got : 4096;
        const int r = httpd_req_recv(req, (char *)buf, want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) { ok = false; break; }
        if (got == 0 && (r < 1 || buf[0] != 0xE9)) { ok = false; err = ESP_ERR_INVALID_ARG; break; }  /* ESP image magic */
        if (esp_ota_write(ota, buf, (size_t)r) != ESP_OK) { ok = false; break; }
        got += (size_t)r;
        atomic_fetch_add(&activity, 1);
    }
    heap_caps_free(buf);
    if (ok) err = esp_ota_end(ota);          /* checks the whole image */
    else if (ota) esp_ota_abort(ota);
    if (ok && err == ESP_OK) err = esp_ota_set_boot_partition(slot);
    atomic_store(&busy, false);
    ESP_LOGI(TAG, "OTA_RESULT,bytes,%u,slot,%s,ok,%d,error,%s", (unsigned)got, slot->label, ok, esp_err_to_name(err));
    if (!ok || err != ESP_OK)
        return send_json_error(req, "400 Bad Request",
                               err == ESP_ERR_INVALID_ARG || err == ESP_ERR_OTA_VALIDATE_FAILED
                                   ? "That is not a valid Sticky Boy firmware file"
                                   : "Update failed. Your current firmware is unchanged.");
    httpd_resp_set_type(req, "application/json");
    esp_err_t sent = httpd_resp_sendstr(req, "{\"ok\":true}");
    atomic_store(&ota_done, true);
    return sent;
}

/* The phone tells the Sticky the time, so game clocks (Pokemon) keep running
 * while the Sticky sleeps. Kept through sleep; lost only when the battery dies. */
static esp_err_t time_post(httpd_req_t *req)
{
    char query[64], raw[24];
    if (httpd_req_get_url_query_str(req, query, sizeof query) != ESP_OK ||
        httpd_query_key_value(query, "t", raw, sizeof raw) != ESP_OK)
        return send_json_error(req, "400 Bad Request", "Missing time");
    const long long t = strtoll(raw, NULL, 10);
    const time_t now = time(NULL);
    if (t > 1700000000LL && (now < 1700000000 || llabs(t - (long long)now) > 5)) {
        struct timeval tv = {.tv_sec = (time_t)t, .tv_usec = 0};
        settimeofday(&tv, NULL);
        ESP_LOGI(TAG, "UPLOAD_TIME_SET,epoch,%lld,was,%lld", t, (long long)now);
    }
    if (t > 1700000000LL) clock_chip_save((time_t)t);   /* keep the clock chip exact too */
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t save_get(httpd_req_t *req)
{
    game_entry_t entry;
    char rom[GAME_PATH_BYTES], save[GAME_PATH_BYTES];
    atomic_fetch_add(&activity, 1);
    if (!query_game(req, &entry, rom, save))
        return send_json_error(req, "404 Not Found", "That game is not on your Sticky");
    FILE *f = fopen(save, "rb");
    if (!f) return send_json_error(req, "404 Not Found", "This game has no save yet");
    char nice[64], header[120];
    game_session_display_name(entry.name, nice, sizeof nice);
    for (char *p = nice; *p; ++p) if (*p == '"' || *p == '\\' || *p == ';') *p = '_';
    snprintf(header, sizeof header, "attachment; filename=\"%s.sav\"", nice);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", header);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    char buf[2048];
    size_t r, sent = 0;
    esp_err_t error = ESP_OK;
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) {
        if ((error = httpd_resp_send_chunk(req, buf, (ssize_t)r)) != ESP_OK) break;
        sent += r;
    }
    fclose(f);
    ESP_LOGI(TAG, "UPLOAD_SAVE_SENT,name,%s,bytes,%u", entry.name, (unsigned)sent);
    if (error != ESP_OK) return error;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t upload_post(httpd_req_t *req)
{
    char query[400], raw[300], name[220];
    if (httpd_req_get_url_query_str(req, query, sizeof query) != ESP_OK ||
        httpd_query_key_value(query, "name", raw, sizeof raw) != ESP_OK)
        return send_json_error(req, "400 Bad Request", "Missing file name");
    url_decode(raw);
    if (!clean_name(raw, name, sizeof name))
        return send_json_error(req, "400 Bad Request", "Not a game file (.gb, .gbc, .gg, .nes, .sfc or .smc)");
    const size_t total = req->content_len;
    if (total < ROM_MIN || total > ROM_MAX)
        return send_json_error(req, "400 Bad Request", "File size must be 16 KB to 4 MB");

    /* With a memory card in, new games go to its "roms" folder. */
    const bool card = game_storage_card_present();
    const char *dir = card ? CARD_DIR : ROM_DIR;
    char path[300], tmp_path[64];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    snprintf(tmp_path, sizeof tmp_path, "%s" TMP_NAME, dir);
    struct stat st;
    char other[300];
    snprintf(other, sizeof other, ROM_DIR "/%s", name);
    if (stat(path, &st) == 0 || stat(other, &st) == 0)
        return send_json_error(req, "409 Conflict", "Already on your Sticky");

    uint64_t fs_total = 0, fs_free = 0;
    if (esp_vfs_fat_info(card ? game_storage_card_root() : game_storage_root(), &fs_total, &fs_free) == ESP_OK &&
        fs_free < (uint64_t)total + 64u * 1024u)
        return send_json_error(req, "507 Insufficient Storage",
                               card ? "Memory card is full. Remove a game first." : "Sticky is full. Remove a game first.");

    atomic_store(&busy, true);
    atomic_fetch_add(&activity, 1);
    (void)mkdir(dir, 0775);
    unlink(tmp_path);
    FILE *f = fopen(tmp_path, "wb");
    if (!f) { atomic_store(&busy, false); return send_json_error(req, "500 Internal Server Error", "Cannot write to storage"); }

    uint8_t *buf = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t header[0x150] = {0};
    size_t got = 0;
    bool ok = buf != NULL;
    while (ok && got < total) {
        size_t want = total - got < 8192 ? total - got : 8192;
        int r = httpd_req_recv(req, (char *)buf, want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) { ok = false; break; }
        if (got < sizeof header) {
            size_t c = sizeof header - got < (size_t)r ? sizeof header - got : (size_t)r;
            memcpy(header + got, buf, c);
        }
        if (fwrite(buf, 1, (size_t)r, f) != (size_t)r) { ok = false; break; }
        got += (size_t)r;
    }
    heap_caps_free(buf);
    if (fclose(f) != 0) ok = false;
    atomic_store(&busy, false);
    atomic_fetch_add(&activity, 1);
    if (!ok) {
        unlink(tmp_path);
        return send_json_error(req, "500 Internal Server Error", "Upload interrupted. Try again.");
    }

    /* Game Boy header: checksum over 0x134..0x14C, Colour-only flag at 0x143.
     * Game Gear (.gg) has no such header: size (multiple of 8 KB) is the check. */
    const char *ext = strrchr(name, '.');
    const bool gamegear = ext && !strcasecmp(ext, ".gg");
    const bool nesgame = ext && !strcasecmp(ext, ".nes");
    const bool snesgame = ext && (!strcasecmp(ext, ".sfc") || !strcasecmp(ext, ".smc"));
    uint8_t x = 0;
    for (unsigned i = 0x134; i <= 0x14C; ++i) x = (uint8_t)(x - header[i] - 1);
    const char *problem = NULL;
    if (snesgame) {   /* Super Nintendo: the header sits at 0x7FC0 or 0xFFC0 (+512 with a copier header) */
        const size_t n = total < 0x10200u ? total : 0x10200u;
        uint8_t *head = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        FILE *t = head ? fopen(tmp_path, "rb") : NULL;
        const bool read_ok = t && fread(head, 1, n, t) == n;
        if (t) fclose(t);
        const char *why = read_ok ? snes_rom_problem(head, total) : "read";
        heap_caps_free(head);
        if (why) {
            static char text[96];
            if (!strcmp(why, "size") || !strcmp(why, "header") || !strcmp(why, "read"))
                snprintf(text, sizeof text, "Not a valid Super Nintendo game file");
            else snprintf(text, sizeof text, "This SNES game needs the %s chip, which the Sticky can't play", why);
            ESP_LOGW(TAG, "UPLOAD_SNES_UNSUPPORTED,name,%s,why,%s", name, why);
            problem = text;
        }
    } else if (nesgame ? memcmp(header, "NES\x1a", 4) != 0 :
        gamegear ? (total % 8192) != 0 || total > 1024u * 1024u : x != header[0x14D])
        problem = nesgame ? "Not a valid NES game file (.nes)" :
                  gamegear ? "Not a valid Game Gear game file" : "Not a valid Game Boy game file";
    else if (nesgame) {
        int m = agnes_ines_mapper(header);
        if (m == 206) m = 4;
        if (m != 0 && m != 1 && m != 2 && m != 3 && m != 4 && m != 7 && m != 66) {
            static char why[96];
            snprintf(why, sizeof why, "This NES game uses cartridge type %d, which the Sticky can't play yet", m);
            ESP_LOGW(TAG, "UPLOAD_NES_MAPPER_UNSUPPORTED,name,%s,mapper,%d", name, m);
            problem = why;
        }
    }
    if (problem) { unlink(tmp_path); return send_json_error(req, "400 Bad Request", problem); }

    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return send_json_error(req, "500 Internal Server Error", "Could not save the game");
    }

    char title[17] = {0};
    const unsigned title_len = (gamegear || nesgame || snesgame) ? 0 : (header[0x143] & 0x80) ? 15 : 16;   /* Game Gear: use the file name */
    for (unsigned i = 0; i < title_len; ++i) {
        uint8_t c = header[0x134 + i];
        if (!c) break;
        title[i] = (c >= 32 && c < 127 && c != '"' && c != '\\') ? (char)c : ' ';
    }
    while (strlen(title) && title[strlen(title) - 1] == ' ') title[strlen(title) - 1] = 0;
    if (!title[0]) snprintf(title, sizeof title, "%.16s", name);

    snprintf(added_title, sizeof added_title, "%s", title);
    atomic_fetch_add(&added_count, 1);
    ESP_LOGI(TAG, "UPLOAD_ADDED,name,%s,title,%s,bytes,%u,card,%d", name, title, (unsigned)total, card);

    char body[120];
    snprintf(body, sizeof body, "{\"ok\":true,\"title\":\"%s%s\"}", title, card ? " (memory card)" : "");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

/* Phones test for internet on these addresses. Answer like the real services
 * so they keep using the Sticky's Wi-Fi instead of dropping it. */
static esp_err_t probe_204(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t probe_apple(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
}

static esp_err_t probe_windows(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "Microsoft Connect Test");
}

static esp_err_t other_get(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", PAGE_URL);
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t wifi_get(httpd_req_t *req);
static esp_err_t wifi_post(httpd_req_t *req);

static esp_err_t start_http(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    /* httpd_start leaks its listening socket when it cannot create its task, and
     * every later start then fails on port 80 until a restart. Check first. */
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    if (largest < 8192 + 4096) {
        ESP_LOGE(TAG, "UPLOAD_NO_MEMORY,internal_largest,%u", (unsigned)largest);
        return ESP_ERR_NO_MEM;
    }
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.stack_size = 8192;
    config.max_uri_handlers = 22;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 15;
    config.send_wait_timeout = 15;
    ESP_RETURN_ON_ERROR(httpd_start(&server, &config), TAG, "httpd");
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_get},
        {.uri = "/list", .method = HTTP_GET, .handler = list_get},
        {.uri = "/upload", .method = HTTP_POST, .handler = upload_post},
        {.uri = "/delete", .method = HTTP_POST, .handler = delete_post},
        {.uri = "/save", .method = HTTP_GET, .handler = save_get},
        {.uri = "/time", .method = HTTP_POST, .handler = time_post},
        {.uri = "/version", .method = HTTP_GET, .handler = version_get},
        {.uri = "/ota", .method = HTTP_POST, .handler = ota_post},
        {.uri = "/cover", .method = HTTP_POST, .handler = cover_post},
        {.uri = "/shots", .method = HTTP_GET, .handler = shots_get},
        {.uri = "/shot", .method = HTTP_GET, .handler = shot_get},
        {.uri = "/wifi", .method = HTTP_GET, .handler = wifi_get},
        {.uri = "/wifi", .method = HTTP_POST, .handler = wifi_post},
        {.uri = "/generate_204", .method = HTTP_GET, .handler = probe_204},
        {.uri = "/gen_204", .method = HTTP_GET, .handler = probe_204},
        {.uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = probe_apple},
        {.uri = "/connecttest.txt", .method = HTTP_GET, .handler = probe_windows},
        {.uri = "/*", .method = HTTP_GET, .handler = other_get},
    };
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; ++i)
        httpd_register_uri_handler(server, &routes[i]);
    return ESP_OK;
}

/* ---------- Tiny DNS: every name points at the Sticky ---------- */

static void dns_main(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(53),
                               .sin_addr.s_addr = htonl(INADDR_ANY)};
    struct timeval tv = {.tv_sec = 0, .tv_usec = 250000};
    if (sock >= 0) {
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        if (bind(sock, (struct sockaddr *)&addr, sizeof addr) != 0) { close(sock); sock = -1; }
    }
    uint8_t pkt[512];
    while (sock >= 0 && !atomic_load(&dns_stop)) {
        struct sockaddr_in from; socklen_t from_len = sizeof from;
        int n = recvfrom(sock, pkt, sizeof pkt - 16, 0, (struct sockaddr *)&from, &from_len);
        if (n < 12) continue;
        /* Find the end of the first question. */
        int p = 12;
        while (p < n && pkt[p]) p += pkt[p] + 1;
        if (p + 5 > n) continue;
        const bool type_a = pkt[p + 1] == 0 && pkt[p + 2] == 1;
        p += 5;
        pkt[2] = 0x81; pkt[3] = 0x80;               /* response, no error */
        pkt[4] = 0; pkt[5] = 1;                     /* one question */
        pkt[6] = 0; pkt[7] = type_a ? 1 : 0;        /* answers */
        memset(pkt + 8, 0, 4);
        if (type_a) {
            const uint8_t answer[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 192, 168, 4, 1};
            memcpy(pkt + p, answer, sizeof answer);
            p += sizeof answer;
        }
        sendto(sock, pkt, p, 0, (struct sockaddr *)&from, from_len);
    }
    if (sock >= 0) close(sock);
    dns_task = NULL;
    vTaskDelete(NULL);
}

/* ---------- Wi-Fi ---------- */

/* Home Wi-Fi is remembered in NVS so later visits are one QR scan, with the
 * phone staying on its normal network. Without it (or if it can't be joined)
 * the Sticky makes its own hotspot instead. */
#define HOME_NS "home_wifi"
static esp_netif_t *sta_netif;
static atomic_uint sta_ip;           /* network byte order, 0 = none */
static atomic_int sta_failures;
static bool home_mode;               /* serving over the home network */
static bool home_failed;             /* had a saved network but couldn't join */
static char home_ssid[33];
static char networks[12][33];
static unsigned network_count;

static bool load_home(char *ssid_out, char *pass_out)
{
    nvs_handle_t h;
    if (nvs_open(HOME_NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t a = 33, b = 65;
    bool ok = nvs_get_str(h, "ssid", ssid_out, &a) == ESP_OK &&
              nvs_get_str(h, "pass", pass_out, &b) == ESP_OK && ssid_out[0];
    nvs_close(h);
    return ok;
}

static esp_err_t save_home(const char *s, const char *p)
{
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(HOME_NS, NVS_READWRITE, &h), TAG, "nvs");
    esp_err_t e = s[0] ? nvs_set_str(h, "ssid", s) : nvs_erase_all(h);
    if (!e && s[0]) e = nvs_set_str(h, "pass", p);
    if (!e) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *got = data;
        atomic_store(&sta_ip, got->ip_info.ip.addr);
        return;
    }
    if (base != WIFI_EVENT) return;
    if (id == WIFI_EVENT_AP_STACONNECTED) { atomic_fetch_add(&stations, 1); atomic_fetch_add(&activity, 1); }
    else if (id == WIFI_EVENT_AP_STADISCONNECTED && atomic_load(&stations) > 0) atomic_fetch_sub(&stations, 1);
    else if (id == WIFI_EVENT_STA_DISCONNECTED) atomic_fetch_add(&sta_failures, 1);
}

static void stop_all(void)
{
    if (server) { httpd_stop(server); server = NULL; }
    if (dns_task) {
        atomic_store(&dns_stop, true);
        for (int i = 0; i < 40 && dns_task; ++i) vTaskDelay(pdMS_TO_TICKS(25));
    }
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event);
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();
    if (ap_netif) { esp_netif_destroy_default_wifi(ap_netif); ap_netif = NULL; }
    if (sta_netif) { esp_netif_destroy_default_wifi(sta_netif); sta_netif = NULL; }
    unlink(ROM_DIR TMP_NAME);
    if (game_storage_card_present()) unlink(CARD_DIR TMP_NAME);
    ESP_LOGI(TAG, "UPLOAD_STOPPED,internal_free,%u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

static esp_err_t net_init(void)
{
    esp_err_t e = esp_netif_init();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return e;
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return e;
    return ESP_OK;
}

static esp_err_t wifi_init_common(void)
{
    sta_netif = esp_netif_create_default_wifi_sta();
    ap_netif = esp_netif_create_default_wifi_ap();
    if (!sta_netif || !ap_netif) return ESP_ERR_NO_MEM;
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "wifi init");
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);
    return ESP_OK;
}

/* Try the remembered home network for up to ~12 s. */
static bool join_home(void)
{
    char pass[65] = {0};
    if (!load_home(home_ssid, pass)) { home_ssid[0] = 0; return false; }
    wifi_config_t sta = {0};
    memcpy(sta.sta.ssid, home_ssid, strlen(home_ssid));
    memcpy(sta.sta.password, pass, strlen(pass));
    sta.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    atomic_store(&sta_ip, 0);
    atomic_store(&sta_failures, 0);
    if (esp_wifi_set_mode(WIFI_MODE_STA) || esp_wifi_set_config(WIFI_IF_STA, &sta) ||
        esp_wifi_start() || esp_wifi_connect()) return false;
    for (int i = 0; i < 240 && !atomic_load(&sta_ip); ++i) {
        if (atomic_load(&sta_failures) >= 3) break;
        if (atomic_load(&sta_failures) && i % 40 == 0) esp_wifi_connect();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (atomic_load(&sta_ip)) return true;
    esp_wifi_disconnect();
    esp_wifi_stop();
    home_failed = true;
    return false;
}

static void scan_networks(void)
{
    network_count = 0;
    wifi_scan_config_t scan = {0};
    if (esp_wifi_scan_start(&scan, true) != ESP_OK) return;
    uint16_t n = 20;
    wifi_ap_record_t *list = heap_caps_calloc(n, sizeof *list, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!list) { esp_wifi_clear_ap_list(); return; }
    if (esp_wifi_scan_get_ap_records(&n, list) == ESP_OK) {
        for (unsigned i = 0; i < n && network_count < 12; ++i) {
            const char *s = (const char *)list[i].ssid;
            if (!s[0] || !strncmp(s, "STICKYBOY-", 10)) continue;
            bool dup = false;
            for (unsigned j = 0; j < network_count; ++j) if (!strcmp(networks[j], s)) dup = true;
            if (!dup) snprintf(networks[network_count++], 33, "%s", s);
        }
    }
    heap_caps_free(list);
}

static esp_err_t start_hotspot(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(ssid, sizeof ssid, "STICKYBOY-%02X%02X", mac[4], mac[5]);
    snprintf(password, sizeof password, "%08u", (unsigned)(esp_random() % 100000000u));

    wifi_config_t ap = {0};
    memcpy(ap.ap.ssid, ssid, strlen(ssid));
    ap.ap.ssid_len = (uint8_t)strlen(ssid);
    memcpy(ap.ap.password, password, strlen(password));
    ap.ap.channel = 6;
    ap.ap.max_connection = 3;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.pmf_cfg.required = false;
    /* AP+STA so the page can offer a list of nearby home networks. */
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap), TAG, "config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    scan_networks();

    /* Tell phones to ask the Sticky for names, so our tiny DNS answers. */
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ESP_IP4TOADDR(192, 168, 4, 1);
    uint8_t offer = 0x02; /* OFFER_DNS: hand out our own address as DNS */
    esp_netif_dhcps_stop(ap_netif);
    esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns);
    esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof offer);
    esp_netif_dhcps_start(ap_netif);
    return ESP_OK;
}

/* ---------- Home Wi-Fi page API ---------- */

static void json_str(char *out, size_t cap, const char *s)
{
    size_t n = 0;
    if (cap < 3) return;
    out[n++] = '"';
    for (; *s && n + 3 < cap; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c < 32) continue;
        if (c == '"' || c == '\\') out[n++] = '\\';
        out[n++] = (char)c;
    }
    out[n++] = '"'; out[n] = 0;
}

static esp_err_t wifi_get(httpd_req_t *req)
{
    char item[80];
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, home_mode ? "{\"mode\":\"home\",\"saved\":" : "{\"mode\":\"hotspot\",\"saved\":");
    json_str(item, sizeof item, home_ssid);
    httpd_resp_sendstr_chunk(req, item);
    httpd_resp_sendstr_chunk(req, home_failed ? ",\"failed\":true,\"networks\":[" : ",\"failed\":false,\"networks\":[");
    for (unsigned i = 0; i < network_count; ++i) {
        if (i) httpd_resp_sendstr_chunk(req, ",");
        json_str(item, sizeof item, networks[i]);
        httpd_resp_sendstr_chunk(req, item);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t wifi_post(httpd_req_t *req)
{
    char body[256] = {0}, s[100] = {0}, p[200] = {0};
    if (req->content_len >= sizeof body) return send_json_error(req, "400 Bad Request", "Too long");
    int got = 0;
    while (got < (int)req->content_len) {
        int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r <= 0) return send_json_error(req, "400 Bad Request", "Try again");
        got += r;
    }
    httpd_query_key_value(body, "ssid", s, sizeof s);
    httpd_query_key_value(body, "pass", p, sizeof p);
    url_decode(s); url_decode(p);
    if (strlen(s) > 32 || strlen(p) > 64 || (p[0] && strlen(p) < 8))
        return send_json_error(req, "400 Bad Request", "Check the Wi-Fi name and password");
    if (save_home(s, p) != ESP_OK)
        return send_json_error(req, "500 Internal Server Error", "Could not save");
    memcpy(home_ssid, s, strlen(s) + 1); /* length checked above */
    home_failed = false;
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, s[0]
        ? "{\"ok\":true,\"message\":\"Saved. Next time: open Add games and scan one code.\"}"
        : "{\"ok\":true,\"message\":\"Forgotten. Next time the Sticky makes its own Wi-Fi.\"}");
}

/* ---------- Screen ---------- */

static void ip_text(char *out, size_t cap)
{
    const uint32_t a = atomic_load(&sta_ip);
    snprintf(out, cap, "%u.%u.%u.%u", (unsigned)(a & 255), (unsigned)((a >> 8) & 255),
             (unsigned)((a >> 16) & 255), (unsigned)(a >> 24));
}

static bool draw(bool joined, unsigned added)
{
    char qr[128], line2[96], ip[48], footer[48];
    const char *title = firmware_mode ? "UPDATE FIRMWARE" : "ADD GAMES";
    if (firmware_mode) {
        char v[64];
        version_text(v, sizeof v);
        for (char *c = v; *c; ++c) if (*c == '(' || *c == ')') *c = ' ';   /* not in the screen font */
        snprintf(footer, sizeof footer, "NOW: %.28s", v);
    } else snprintf(footer, sizeof footer, "%s", added ? "TAP SCREEN TO PLAY" : "DONE: TAP SCREEN OR ANY BUTTON");
    if (added) snprintf(line2, sizeof line2, "ADDED: %.24s", added_title);
    if (home_mode) {
        ip_text(ip, sizeof ip);
        snprintf(qr, sizeof qr, "http://%s/", ip);
        if (!added) snprintf(line2, sizeof line2, "OR OPEN %s", ip);
        screen_draw_qr_page(screen_panel(), title, qr, "SCAN WITH YOUR PHONE CAMERA", line2, footer);
    } else if (!joined) {
        snprintf(qr, sizeof qr, "WIFI:T:WPA;S:%s;P:%s;;", ssid, password);
        snprintf(line2, sizeof line2, "WIFI %s PASS %s", ssid, password);
        screen_draw_qr_page(screen_panel(), title, qr, "1. SCAN WITH PHONE CAMERA", line2, footer);
    } else {
        if (!added) snprintf(line2, sizeof line2, "OR OPEN %s", AP_IP);
        screen_draw_qr_page(screen_panel(), title, PAGE_URL,
                            firmware_mode ? "2. SCAN TO OPEN UPDATE PAGE" : "2. SCAN TO OPEN UPLOAD PAGE", line2, footer);
    }
    return screen_present(true);
}

static bool run(void);
bool upload_mode_run(void) { firmware_mode = false; return run(); }
void upload_mode_firmware(void) { firmware_mode = true; (void)run(); firmware_mode = false; }

static bool run(void)
{
    if (game_storage_mount() != ESP_OK) {
        menu_notice("STORAGE ERROR", "CANNOT OPEN GAME STORAGE", "");
        return false;
    }
    (void)game_session_ensure_saved();   /* so "Save file" on the phone is up to date */
    (void)game_session_unload_if_short(75000);   /* Wi-Fi needs internal RAM a loaded game may hold */
    const bool card = game_storage_card_hold(true);
    ESP_LOGI(TAG, "UPLOAD_CARD,%d", card);
    screen_prompt(firmware_mode ? "UPDATE FIRMWARE" : "ADD GAMES", "STARTING WIFI...");
    atomic_store(&stations, 0);
    atomic_store(&dns_stop, false);
    atomic_store(&busy, false);
    atomic_store(&ota_done, false);
    home_mode = false; home_failed = false; network_count = 0;
    const unsigned added_at_start = atomic_load(&added_count);
    screen_release_memory();  /* display working memory lives in internal RAM; Wi-Fi needs it */
    ESP_LOGI(TAG, "UPLOAD_START,internal_free,%u,internal_largest,%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    /* The web server's 8 KB task stack must be internal RAM (it writes to flash) and in
     * one piece. Wi-Fi start-up splits the free internal RAM into small pieces, so start
     * the server first, while a big enough piece is still there. */
    esp_err_t error = net_init();
    if (!error) error = start_http();
    if (!error) error = wifi_init_common();
    if (!error) home_mode = join_home();
    if (!error && !home_mode) error = start_hotspot();
    if (!error && !home_mode && xTaskCreate(dns_main, "dns", 3072, NULL, 5, &dns_task) != pdPASS)
        error = ESP_ERR_NO_MEM;
    if (error) {
        ESP_LOGE(TAG, "UPLOAD_START_FAILED,error,%s", esp_err_to_name(error));
        stop_all();
        game_storage_card_hold(false);
        menu_notice("WIFI ERROR", "RESTART THE STICKY,", "THEN OPEN ADD GAMES FIRST");
        return false;
    }
    ESP_LOGI(TAG, "UPLOAD_READY,mode,%s", home_mode ? "home" : "hotspot");

    bool joined = false;
    unsigned shown_added = 0, seen_activity = atomic_load(&activity);
    int64_t last_activity = esp_timer_get_time();
    if (!draw(false, 0)) { stop_all(); game_storage_card_hold(false); return false; }
    input_wait_release();
    input_clear_events();
    const uint32_t taps_at_start = sticky_touch_taps();
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (screen_service() < 0) break;
        if (atomic_load(&ota_done)) {
            vTaskDelay(pdMS_TO_TICKS(1500));   /* let the phone get its answer */
            stop_all();
            game_storage_card_hold(false);
            screen_prompt("FIRMWARE UPDATED", "RESTARTING...");
            vTaskDelay(pdMS_TO_TICKS(800));
            esp_restart();
        }
        /* Finish on any side button or any tap on the screen. */
        if (input_hardware_event() != INPUT_NONE) break;
        if (sticky_touch_taps() != taps_at_start) break;
        /* Save battery: close after 5 quiet minutes. */
        if (atomic_load(&activity) != seen_activity || atomic_load(&busy)) {
            seen_activity = atomic_load(&activity);
            last_activity = esp_timer_get_time();
        } else if (esp_timer_get_time() - last_activity > 5LL * 60 * 1000000) break;
        const bool now_joined = joined || atomic_load(&stations) > 0;
        const unsigned now_added = atomic_load(&added_count) - added_at_start;
        if (now_joined != joined || now_added != shown_added) {
            joined = now_joined;
            shown_added = now_added;
            if (!draw(joined, shown_added)) break;
        }
    }
    stop_all();
    game_storage_card_hold(false);
    game_session_forget_if_deleted();
    input_wait_release();
    input_clear_events();
    return atomic_load(&added_count) != added_at_start;
}
