#!/bin/sh
set -eu
ROOT=/mnt/d/AI/Trae/workspaces/短信转发/smswebhook
TMP=/tmp/swtest
rm -rf "$TMP"
mkdir -p "$TMP"

python3 - "$TMP/sms.db" <<'PY'
import sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("CREATE TABLE sms(id INTEGER PRIMARY KEY, Number TEXT, Tag TEXT, Content TEXT, Year INT, Month INT, Day INT, Hour INT, Minute INT, Second INT, ind TEXT)")
rows = [
 (1,'10086','','历史短信不应被推送',2026,10,1,9,0,0,'0'),
 (2,'10086','','【话费账单】您本月消费36.00元',2026,11,27,10,30,15,'0'),
 (3,'95588','','验证码 123456',2026,11,27,10,31,2,'0'),
]
db.executemany("INSERT INTO sms VALUES(?,?,?,?,?,?,?,?,?,?,?)", rows)
db.commit()
PY

cat > "$TMP/conf.txt" <<EOF
enabled=1
listen_port=19095
interval=5
baseline=1
sms_db=$TMP/sms.db
msisdn=13800000000
headtxt=
tailtxt=
t0_enabled=1
t0_name=本地测试
t0_platform=custom
t0_webhook=http://127.0.0.1:19096/hook
t0_ctype=application/json;charset=utf-8
t0_body={"text":"{{json_text}}"}
EOF

python3 - "$TMP" <<'PY' &
import http.server, socketserver, sys, json
class H(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        n = int(self.headers.get('Content-Length','0'))
        body = self.rfile.read(n).decode('utf-8','replace')
        with open(sys.argv[1] + '/hook.log','a') as f:
            f.write(self.path + ' | ' + self.headers.get('Content-Type','') + ' | ' + body + '\n')
        self.send_response(200); self.send_header('Content-Length','2'); self.end_headers(); self.wfile.write(b'ok')
    def log_message(self, *a): pass
socketserver.TCPServer.allow_reuse_address = True
with socketserver.TCPServer(('127.0.0.1',19096), H) as s:
    s.serve_forever()
PY
HOOK_PID=$!

"$ROOT/output/smswebhook-host" -c "$TMP/conf.txt" > "$TMP/stdout.log" 2>&1 &
APP_PID=$!
sleep 1

echo "== status =="
curl -s http://127.0.0.1:19095/api/status; echo
echo "== config =="
curl -s http://127.0.0.1:19095/api/config; echo
echo "== index bytes =="
curl -s http://127.0.0.1:19095/ | wc -c
echo "== check =="
curl -s -X POST http://127.0.0.1:19095/api/check; echo
echo "== 新增短信后立即检查 =="
python3 - "$TMP/sms.db" <<'PY'
import sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("INSERT INTO sms VALUES(4,'10010','','新的测试短信内容',2026,11,28,20,45,0,'0')")
db.commit()
PY
curl -s -X POST http://127.0.0.1:19095/api/check; echo
echo "== messages =="
curl -s http://127.0.0.1:19095/api/messages; echo
echo "== test =="
curl -s -X POST http://127.0.0.1:19095/api/test; echo
echo "== 保存配置（切换企业微信模板）=="
curl -s -X POST http://127.0.0.1:19095/api/config \
  -H 'Content-Type: application/x-www-form-urlencoded' \
  --data 'interval=6&listen_port=19095&sms_db='"$TMP"'/sms.db&msisdn=13800000000&headtxt=%E5%89%8D%E7%BC%80&tailtxt=&enabled=1&baseline=1&t0_enabled=1&t0_name=%E4%BC%81%E5%BE%AE&t0_platform=wecom&t0_webhook=http%3A%2F%2F127.0.0.1%3A19096%2Fhook2&t0_ctype=&t0_body='; echo
echo "== 保存后配置 =="
curl -s http://127.0.0.1:19095/api/config; echo
echo "== 再次测试（企业微信模板）=="
curl -s -X POST http://127.0.0.1:19095/api/test; echo
echo "== saved config =="
cat "$TMP/conf.txt"
echo "== hook log =="
cat "$TMP/hook.log" 2>/dev/null || echo "(no hook)"
echo "== app log tail =="
tail -12 "$TMP/stdout.log"

kill $APP_PID $HOOK_PID 2>/dev/null || true
