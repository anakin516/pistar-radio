"""Python 3 + requests. Five-city independent API check, --cache reads saved responses."""
import datetime, json, re, sys
from pathlib import Path
import requests

root = Path(__file__).resolve().parents[1]
cache = root/'.pio'
cache.mkdir(exist_ok=True)
release = root/'release'
release.mkdir(exist_ok=True)
url = 'https://de1.api.radio-browser.info/json/stations/search?countrycode=CN&hidebroken=true&order=clickcount&reverse=true&limit=20'
queries = {}
session = requests.Session()
session.headers['User-Agent'] = 'CityRadio/1.0.69 regression'

def fetch(term):
    if term not in queries:
        path = cache/(term+'.json')
        if '--cache' not in sys.argv:
            key = 'state' if term.endswith(' Sheng') else 'name'
            r = session.get(url, params={key:term}, timeout=20)
            r.raise_for_status()
            path.write_text(json.dumps([datetime.datetime.now().astimezone().isoformat(), r.url, r.json()], ensure_ascii=False), 'utf8')
        queries[term] = json.loads(path.read_text('utf8'))
    return queries[term][2]

def merge(dst, row):
    name = re.sub(r'(?i)(?:（HLS）|\(HLS\)|\[HLS\]|[ _-]HLS)$','',row['name'].strip()).strip()
    u = row['url_resolved'] or row['url']
    hls = row['hls'] or '.m3u' in u.lower()
    if not u or not row['lastcheckok'] or '彩排' in name: return
    if not hls and '.mp3' not in u.lower() and not re.search('mp3|mpeg',row['codec'],re.I): return
    if not hls: u = re.sub('^https://lhttp','http://lhttp',u)
    for n, addresses in dst:
        if n.lower() == name.lower() or u in addresses:
            addresses.add(u)
            return
    dst.append((name, {u}))

cases = [('石家庄','Shijiazhuang','河北','Hebei Sheng'),('唐山','Tangshan','河北','Hebei Sheng'),('保定','Baoding','河北','Hebei Sheng'),('郑州','Zhengzhou','河南','Henan Sheng'),('武汉','Wuhan','湖北','Hubei Sheng')]
report = ['Radio Browser 官方镜像实测，Python 独立核对。原始数按每个查询可用台去重后相加。', '包含实际 name 和 state，未记录播放地址。省名结果仅对照，市级不再请求省名补台。']
for cn, en, prov, state in cases:
    terms = [cn,en] + (['Shikiachwang'] if cn == '石家庄' else [])
    result = []
    total = other = provincial = 0
    fetch(prov)
    for term in terms + [state]:
        batch = []
        for row in fetch(term): merge(batch,row)
        for n, urls in batch:
            total += 1
            if not any(t.lower() in n.lower() for t in terms):
                if prov in n: provincial += 1
                else: other += 1
                continue
            assert not any(t in n for t in ['唐山','石家庄','保定','沧州','衡水','邢台','鹿泉','承德','张家口','武汉','郑州','黄石','十堰','襄阳','洛阳','南阳','周口'] if t != cn), n
            if not any(name == n or urls & addresses for name, addresses in result): result.append((n,urls))
    assert result,cn
    if cn == '石家庄': assert sum(n.startswith('Shikiachwang') for n,_ in result) == 3
    summary = f'{cn}  原始 {total}  非本市排除 {other}  省级 {provincial}  重复 {total-other-provincial-len(result)}  保留 {len(result)}  PASS'
    print(summary)
    report.extend([summary, '  '+' / '.join(n for n,urls in result)])
for term,(time,query,rows) in queries.items():
    report += ['', f'{time}  {term}  HTTP 200  {len(rows)} 条', query, 'name | state | codec | hls']
    report += [' | '.join(str(r[k]) for k in ['name','state','codec','hls']) for r in rows]
(release/'catalog-regression.txt').write_text('\n'.join(report)+'\n','utf8')
