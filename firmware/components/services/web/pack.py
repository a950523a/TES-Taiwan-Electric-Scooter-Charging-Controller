#!/usr/bin/env python3
"""把 web/ 的檔案壓成一份 C 原始碼（建置時由 CMakeLists.txt 執行）：pack.py <web 目錄> <輸出.c>

  * gzip：/control 從 135 KB 變 40 KB 以下。訊號差的時候，傳輸量就是等待時間
  * 去掉整行 // 註解和行首縮排（樣板字串裡面不動），不改其他東西
  * i18n.js 的對照表拆成 i18n-en.js，只有英文模式才下載（中文模式省 25 KB）
  * i18n 檔的網址帶內容雜湊（?v=），瀏覽器可以永久快取；頁面自己用 ETag 問，沒變只回 304
"""
import gzip, hashlib, pathlib, re, sys

web, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
HTML, JS, SVG = 'text/html; charset=utf-8', 'application/javascript; charset=utf-8', 'image/svg+xml'


def read(name):
    return (web / name).read_text(encoding='utf-8-sig').replace('\r\n', '\n')


def slim(s):
    keep, tpl = [], False                       # tpl：在跨行的 `樣板字串` 裡
    for line in s.split('\n'):
        t = line if tpl else line.strip()
        if not tpl and t.startswith('//'):
            continue
        if len(re.findall(r'(?<!\\)`', t)) % 2:
            tpl = not tpl
        keep.append(t)
    if tpl:
        sys.exit('pack.py: unbalanced ` — cannot tell strings from code')
    return '\n'.join(keep)


def sha(s):
    return hashlib.sha256(s.encode()).hexdigest()[:12]


def once(s, old, new, what):
    if s.count(old) != 1:
        sys.exit(f'pack.py: {what}: expected 1 match, found {s.count(old)}')
    return s.replace(old, new)


i18n = read('i18n.js')
m = re.search(r'^  var EN = \{\n.*?^  \};\n', i18n, re.S | re.M)
if not m:
    sys.exit('pack.py: dictionary not found in i18n.js')
en = slim('window.TES_EN = ' + m[0].split('=', 1)[1].strip())
core = slim(i18n.replace(m[0], "  var EN = null;\n  if (lang === 'en') document.write('<script src=\"/i18n-en.js?v=%s\"><\\/script>');\n" % sha(en)))


def page(name):
    s = once(read(name), 'src="/i18n.js"', f'src="/i18n.js?v={sha(core)}"', name)
    return slim(s)


files = [('index', HTML, page('index.html')), ('devices', HTML, page('devices.html')), ('hw', HTML, page('hw.html')),
         ('i18n', JS, core), ('i18n_en', JS, en), ('sw', JS, slim(read('sw.js'))),
         ('manifest', 'application/manifest+json', read('manifest.json')),
         ('icon', SVG, read('icon.svg')), ('board_base', SVG, read('hw_board_base.svg'))]

c = ['// 由 web/pack.py 產生，不要手改', '#include "web_assets.h"']
for name, ctype, text in files:
    z = gzip.compress(text.encode(), 9, mtime=0)
    c.append(f'static const uint8_t d_{name}[] = {{{",".join(map(str, z))}}};')
    c.append(f'const web_asset_t web_{name} = {{ d_{name}, sizeof d_{name}, "{ctype}", "\\"{sha(text)}\\"" }};')
out.write_text('\n'.join(c) + '\n', encoding='utf-8', newline='\n')
