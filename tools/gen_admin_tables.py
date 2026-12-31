# -*- coding: utf-8 -*-
"""
生成 src/admin_tables.inc —— 全国行政区划识别用的静态表。

数据源: GeoNames cities500 (CC BY 4.0, WGS-84)
        https://download.geonames.org/export/dump/cities500.zip
        本工程 tools/gen_city_coords.py 用的就是同一份数据。

用法:
    python tools/gen_admin_tables.py <cities500.zip> [输出路径]

产出三张表:
  kAdminProvs[34]    省/自治区/直辖市/特别行政区: 简称 / 全称 / Radio Browser 的 state 字段
  kAdminCities[N]    地级行政区 (含省直辖县级行政区): 中文名 / 拼音 / 所属省索引
  kAdminPoints[M]    行政驻地点: lat / lon / 所属地级索引
  kProvAliases[]     省级台名的旧式拼音/英文别名 -> 省索引
  kCityAliases[]     市级台名的旧式拼音/英文别名 -> 地级索引

判定链 (全部只用 WGS-84, 不引入 GCJ-02):
  GPS 经纬度 -> 最近行政驻地点 -> 地级索引 -> 省索引
  电台 -> (台名关键词 + 目录返回的 state 字段 + 城市别名表) 组合判定 -> 省/地级
"""
import sys, io, re, zipfile, collections, os

# ---------------------------------------------------------------- 省表
# GeoNames CN admin1 代码 -> 省简称 (按 cities500 里每个 admin1 的省会点实测核对)
A1 = {
    "01": "安徽", "02": "浙江", "03": "江西", "04": "江苏", "05": "吉林", "06": "青海",
    "07": "福建", "08": "黑龙江", "09": "河南", "10": "河北", "11": "湖南", "12": "湖北",
    "13": "新疆", "14": "西藏", "15": "甘肃", "16": "广西", "18": "贵州", "19": "辽宁",
    "20": "内蒙古", "21": "宁夏", "22": "北京", "23": "上海", "24": "山西", "25": "山东",
    "26": "陕西", "28": "天津", "29": "云南", "30": "广东", "31": "海南", "32": "四川",
    "33": "重庆",
}
# 34 个省级行政区: (简称, 全称, Radio Browser 的 state 字段)
PROVS = [
    ("北京", "北京市", "Beijing Shi"),
    ("天津", "天津市", "Tianjin Shi"),
    ("河北", "河北省", "Hebei Sheng"),
    ("山西", "山西省", "Shanxi Sheng"),
    ("内蒙古", "内蒙古自治区", "Nei Mongol Zizhiqu"),
    ("辽宁", "辽宁省", "Liaoning Sheng"),
    ("吉林", "吉林省", "Jilin Sheng"),
    ("黑龙江", "黑龙江省", "Heilongjiang Sheng"),
    ("上海", "上海市", "Shanghai Shi"),
    ("江苏", "江苏省", "Jiangsu Sheng"),
    ("浙江", "浙江省", "Zhejiang Sheng"),
    ("安徽", "安徽省", "Anhui Sheng"),
    ("福建", "福建省", "Fujian Sheng"),
    ("江西", "江西省", "Jiangxi Sheng"),
    ("山东", "山东省", "Shandong Sheng"),
    ("河南", "河南省", "Henan Sheng"),
    ("湖北", "湖北省", "Hubei Sheng"),
    ("湖南", "湖南省", "Hunan Sheng"),
    ("广东", "广东省", "Guangdong Sheng"),
    ("广西", "广西壮族自治区", "Guangxi Zhuangzu Zizhiqu"),
    ("海南", "海南省", "Hainan Sheng"),
    ("重庆", "重庆市", "Chongqing Shi"),
    ("四川", "四川省", "Sichuan Sheng"),
    ("贵州", "贵州省", "Guizhou Sheng"),
    ("云南", "云南省", "Yunnan Sheng"),
    ("西藏", "西藏自治区", "Xizang Zizhiqu"),
    ("陕西", "陕西省", "Shaanxi Sheng"),
    ("甘肃", "甘肃省", "Gansu Sheng"),
    ("青海", "青海省", "Qinghai Sheng"),
    ("宁夏", "宁夏回族自治区", "Ningxia Huizu Zizhiqu"),
    ("新疆", "新疆维吾尔自治区", "Xinjiang Uygur Zizhiqu"),
    ("台湾", "台湾省", "Taiwan Sheng"),
    ("香港", "香港特别行政区", "Hong Kong SAR"),
    ("澳门", "澳门特别行政区", "Macau SAR"),
]
PROV_IDX = {p[0]: i for i, p in enumerate(PROVS)}

# ------------------------------------------------- 地级中文名人工校正
# cities500 的 admin2 分组偶尔会把组内最大人口点落到一个县上, 或者组内根本没有
# 以「市」结尾的中文别名。下面这些是逐组核对组内点位后给出的人工校正。
# 未列出的组若仍取不到中文名, cn 留空 (只做拼音/英文匹配), 并记入 P3 作业单。
CITY_CN_OVERRIDE = {
    ("云南", "5331"): "德宏",        # 组内含芒市/勐卯(瑞丽)/盈江/陇川 -> 德宏州
    ("青海", "6322"): "海北",        # 浩门镇(门源)/祁连 -> 海北州
    ("青海", "6326"): "果洛",        # 玛沁县 = 果洛州府
    ("青海", "6325"): "海南州",      # 共和县 = 青海海南州府; 刻意写成「海南州」避免与海南省撞名
    ("西藏", "5425"): "阿里",        # 噶尔县 = 阿里地区
    ("新疆", "6527"): "博尔塔拉",    # 博乐 = 博州首府
    ("上海", "12324204"): "上海",
    ("天津", "12324202"): "天津",
    ("北京", "11876380"): "北京",
    ("重庆", "8739734"): "重庆",
    ("海南", "12324209"): "澄迈",
    ("海南", "12324195"): "乐东",
    ("海南", "12324201"): "陵水",
    ("海南", "12324208"): "琼中",
    ("海南", "12324207"): "白沙",
    ("海南", "12324203"): "保亭",
    ("海南", "12324198"): "临高",
    ("海南", "12324205"): "屯昌",
    ("海南", "12324197"): "昌江",
    ("海南", "12324206"): "定安",
    ("湖北", "12324199"): "潜江",    # 省直辖县级市
    ("湖北", "12324193"): "仙桃",    # 省直辖县级市
    ("湖北", "1795614"): "神农架",   # 松柏 = 神农架林区政府驻地
    ("河南", "4112"): "三门峡",      # 组内含义马/渑池/卢氏/灵宝
    ("河南", "4115"): "信阳",        # 组内含潢川/息县/新县/淮滨/明港
    ("福建", "3502"): "厦门",        # 组内含新店/石井/莲河/澳头 (翔安)
    ("广西", "4514"): "崇左",
    ("内蒙古", "1529"): "阿拉善",    # 巴彦浩特 = 阿拉善左旗
    ("吉林", "2202"): "吉林",        # 吉林市 (与省同名, 匹配时靠 state + 「市」后缀区分)
    ("黑龙江", "2327"): "大兴安岭",  # 组内含塔河/西林吉/新林/图强
    # 故意留空 (拿不准, 不编造): 湖北 12324200 / 湖北 4207 / 河南 1408
}

# ------------------------------------------------- 地级名 + 拼音双修正
# cities500 的 admin2 分组代表点有时落到州府所在的城市/县上 (如延吉=延边州府、
# 蒙自=红河州府、兴义=黔西南州府), 或者代表点被选成一个镇 (如厦门组选到新店)。
# 下面按 (省, 代表点英文名) 逐条校正中文名与拼音。
CITY_FIX = {
    ("吉林", "Longshan"): ("辽源", "Liaoyuan"),
    ("吉林", "Yanji"): ("延边", "Yanbian"),
    ("福建", "Xindian"): ("厦门", "Xiamen"),
    ("河南", "Xinxiang"): ("新乡", "Xinxiang"),
    ("河南", "Yima"): ("三门峡", "Sanmenxia"),
    ("河南", "Huangchuan"): ("信阳", "Xinyang"),
    ("湖南", "Heshan"): ("益阳", "Yiyang"),
    ("湖南", "Chenzhou"): ("郴州", "Chenzhou"),
    ("湖南", "Jishou"): ("湘西", "Xiangxi"),
    ("广东", "Jieyang"): ("揭阳", "Jieyang"),
    ("云南", "Jianshui"): ("普洱", "Pu'er"),
    ("云南", "Mengzi"): ("红河", "Honghe"),
    ("云南", "Yunjinghong"): ("西双版纳", "Xishuangbanna"),
    ("云南", "Longling County"): ("德宏", "Dehong"),
    ("云南", "Lushui"): ("怒江", "Nujiang"),
    ("云南", "Shangri-La"): ("迪庆", "Diqing"),
    ("青海", "Nianbo"): ("海东", "Haidong"),
    ("青海", "Xihai Town"): ("海北", "Haibei"),
    ("青海", "Tongren"): ("黄南", "Huangnan"),
    ("青海", "Qabqa"): ("海南州", "Hainan Zhou"),
    ("青海", "Maqin County"): ("果洛", "Guoluo"),
    ("青海", "Huatugou"): ("海西", "Haixi"),
    ("四川", "Barkam"): ("阿坝", "Aba"),
    ("四川", "Kangding"): ("甘孜", "Ganzi"),
    ("四川", "Xichang"): ("凉山", "Liangshan"),
    ("内蒙古", "Ulanhot"): ("兴安盟", "Hinggan"),
    ("内蒙古", "Xilinhot"): ("锡林郭勒", "Xilingol"),
    ("甘肃", "Hezuo"): ("甘南", "Gannan"),
    ("甘肃", "Linxia Chengguanzhen"): ("临夏", "Linxia"),
    ("新疆", "Korla"): ("巴音郭楞", "Bayingol"),
    ("新疆", "Artux"): ("克孜勒苏", "Kizilsu"),
    ("新疆", "Gujangbagh"): ("和田", "Hotan"),
    ("新疆", "Ghulja"): ("伊犁", "Yili"),
    ("新疆", "Jinshanlu"): ("阿勒泰", "Altay"),
    ("贵州", "Xingyi"): ("黔西南", "Qianxinan"),
    ("贵州", "Kaili"): ("黔东南", "Qiandongnan"),
    ("贵州", "Duyun"): ("黔南", "Qiannan"),
    ("湖北", "Huangzhou"): ("黄冈", "Huanggang"),
    ("湖北", "Xiangyang"): ("襄阳", "Xiangyang"),   # 2010 年襄樊改名襄阳
    ("陕西", "Yulinshi"): ("榆林", "Yulin"),
    ("海南", "Nada"): ("儋州", "Danzhou"),
    ("黑龙江", "Tahe"): ("大兴安岭", "Daxing'anling"),
}

# ------------------------------------------------- 丢弃的分组
# 这些组是 GeoNames 的合成码产物, 与同省相邻的地级重叠 (点会落到同一个地方),
# 保留只会把该区域的位置判到一个没有可靠名字的“市”上。
CITY_DROP = {
    ("河南", "Hubin"),        # 三门峡市湖滨区, 1 个 pop=0 的点
    ("湖北", "Yanglinwei"),   # 仙桃/潜江的乡镇被拆成另一组, 15 个 pop=0 的点
}

# 台湾整体当作一个「市」(与省同名), 避免 22 个 PPLA2 分组带来的命名噪声;
# 台湾的台名别名统一走 kCityAliases。
TW_SINGLE = True
TW_ALIAS = ["台北", "新北", "桃园", "新竹", "苗栗", "台中", "彰化", "南投", "云林",
            "嘉义", "台南", "高雄", "屏东", "宜兰", "花莲", "台东", "基隆", "澎湖",
            "金门", "连江", "马祖"]

# ------------------------------------------------- 旧式拼音/英文别名
# 覆盖率审计发现 81 条属地明确但台名是旧式拼音/英文的真本地台被漏掉。
# 这里只收能明确对应的写法; 拿不准的一律不收, 记入 P3 作业单。
PROV_ALIAS = [
    ("Kiangsu", "江苏"), ("Kiangsi", "江西"), ("Shansi", "山西"), ("Shantung", "山东"),
    ("Hopei", "河北"), ("Ningsia", "宁夏"), ("Szechwan", "四川"), ("Szechuan", "四川"),
    ("Shensi", "陕西"), ("Kansu", "甘肃"), ("Chekiang", "浙江"), ("Fukien", "福建"),
    ("Kwangtung", "广东"), ("Kwangsi", "广西"), ("Kweichow", "贵州"), ("Honan", "河南"),
    ("Hupeh", "湖北"), ("Anhwei", "安徽"), ("Kirin", "吉林"), ("Heilungkiang", "黑龙江"),
    ("Tsinghai", "青海"), ("Sinkiang", "新疆"), ("Mongolia", "内蒙古"),
    ("Inner Mongolia", "内蒙古"), ("Tibet", "西藏"), ("Xizang", "西藏"),
]
CITY_ALIAS = [
    ("Shikiachwang", "石家庄"), ("Tsingtao", "青岛"), ("Chengtu", "成都"),
    ("Changchi", "长治"), ("Haikow", "海口"), ("Kweiyang", "贵阳"),
    ("Urumtsi", "乌鲁木齐"), ("Hotse", "菏泽"), ("Canton", "广州"),
    ("Peony River", "牡丹江"), ("Kingling", "南京"), ("Alxa", "阿拉善"),
    ("RTHK", "香港"), ("Hong Kong", "香港"), ("Macau", "澳门"),
]
# 区县/县级市 -> 所属地级 (用于把区县级台归到本市)
DISTRICT_TO_CITY = [
    ("萧山", "杭州"), ("上虞", "绍兴"), ("开化", "衢州"), ("龙游", "衢州"),
    ("新昌", "绍兴"), ("余姚", "宁波"), ("云和", "丽水"), ("文成", "温州"),
    ("武义", "金华"), ("延吉", "延边"), ("蒙自", "红河"), ("兴义", "黔西南"),
    ("凯里", "黔东南"), ("都匀", "黔南"), ("景洪", "西双版纳"), ("泸水", "怒江"),
    ("香格里拉", "迪庆"), ("马尔康", "阿坝"), ("康定", "甘孜"), ("西昌", "凉山"),
    ("乌兰浩特", "兴安盟"), ("锡林浩特", "锡林郭勒"), ("合作", "甘南"),
    ("库尔勒", "巴音郭楞"), ("阿图什", "克孜勒苏"), ("伊宁", "伊犁"),
    ("巴彦浩特", "阿拉善"), ("吉首", "湘西"), ("同仁", "黄南"), ("共和", "海南州"),
    ("玛沁", "果洛"), ("格尔木", "海西"), ("茫崖", "海西"), ("花土沟", "海西"),
    ("噶尔", "阿里"), ("松柏", "神农架"), ("金城", "神农架"),
    ("Siaoshan", "杭州"), ("Shangyu", "绍兴"), ("Kaihwa", "衢州"),
    ("Lungyou", "衢州"), ("Sinchang", "绍兴"), ("Yurao", "宁波"),
    ("Yunho", "丽水"), ("Wencheng", "温州"), ("Wuyi", "金华"),
    # 常见县级市/区 -> 所属地级
    ("昆山", "苏州"), ("义乌", "金华"), ("慈溪", "宁波"), ("余杭", "杭州"),
    ("富阳", "杭州"), ("临安", "杭州"), ("诸暨", "绍兴"), ("嵊州", "绍兴"),
    ("海宁", "嘉兴"), ("桐乡", "嘉兴"), ("平湖", "嘉兴"), ("温岭", "台州"),
    ("临海", "台州"), ("玉环", "台州"), ("瑞安", "温州"), ("乐清", "温州"),
    ("龙港", "温州"), ("永康", "金华"), ("东阳", "金华"), ("兰溪", "金华"),
    ("江山", "衢州"), ("建德", "杭州"),
]

# 繁简 / 异体 -> 简体 (只影响实际出现的字, 多写无害)
_TRAD = ("慶烏齊雲済寧廣臺灣國蘇閩贛魯粵瓊貴陝遼連長徳浜恵仏門東鉄銀錦欽楡爾竜綏綿義興蓮蘭貢賀陽紹銅"
         "頂順頭饒鴨鶏鶴鷹黃崗嶺園塩渓営圖圓馬鳥魚開關鄭許駐從雙風飛樂業產內縣區鎮場橋樓圍壩壯聲處備復"
         "懷戰據擴換擊數斷時書會權標樣機檢歐歡歲歷歸殘殺氣漢湯溝滿濱濰濤為無煉熱爭獨獲環現畢異當監盡礦礎"
         "禮種積稱穩窮競筆節範築簡糧經結給統絲維網總縱織繼續纖羅習聯職聽肅臨舊舉藝糾紀約紅納紐純紙紛紡細"
         "紳終組綁繞繪絡絕絞絳絹紗級紛綜綻縮縷繽繼纜蟻衆衆")
_SIMP = ("庆乌齐云济宁广台湾国苏闽赣鲁粤琼贵陕辽连长德滨惠佛门东铁银锦钦榆尔龙绥绵义兴莲兰贡贺阳绍铜"
         "顶顺头饶鸭鸡鹤鹰黄岗岭园盐溪营图圆马鸟鱼开关郑许驻从双风飞乐业产内县区镇场桥楼围坝壮声处备复"
         "怀战据扩换击数断时书会权标样机检欧欢岁历归残杀气汉汤沟满滨潍涛为无炼热争独获环现毕异当监尽矿础"
         "礼种积称稳穷竞笔节范筑简粮经结给统丝维网总纵织继续纤罗习联职听肃临旧举艺纠纪约红纳纽纯纸纷纺细"
         "绅终组绑绕绘络绝绞绛绢纱级纷综绽缩缕缤继缆蚁众众")
TRAD2SIMP = str.maketrans(_TRAD, _SIMP)

KEEP_FCODE = {"PPLA", "PPLA2", "PPLA3", "PPLC"}


def cjk(text):
    return re.findall(r"[\u4e00-\u9fff]{2,}", text)


def load(zip_path):
    z = zipfile.ZipFile(zip_path)
    f = io.TextIOWrapper(z.open("cities500.txt"), encoding="utf-8")
    out = []
    for line in f:
        p = line.rstrip("\n").split("\t")
        if len(p) < 15 or p[6] != "P":
            continue
        if p[8] not in ("CN", "HK", "MO", "TW"):
            continue
        out.append(p)
    return out


def build(rows):
    # ---- 大陆: 按 (省, admin2) 分组
    groups = collections.defaultdict(list)
    for p in rows:
        if p[8] != "CN":
            continue
        prov = A1.get(p[10])
        if prov and p[11]:
            groups[(prov, p[11])].append(p)

    cities = []          # (cn, en, provIdx, isCapital)
    points = []          # (lat, lon, cityIdx)
    dropped = []
    # 每个省的省会/首府所在的地级: 组内含 PPLA (或北京的 PPLC) 的那个组
    capitalOf = {}
    for key, lst in groups.items():
        for p in lst:
            if p[7] in ("PPLA", "PPLC"):
                capitalOf[key[0]] = key
                break
    for key in sorted(groups.keys(), key=lambda k: (PROV_IDX[k[0]], k[1])):
        prov, a2 = key
        lst = groups[key]
        # 代表点: PPLC/PPLA/PPLA2 优先, 其次人口最大
        rep = None
        for want in ("PPLC", "PPLA", "PPLA2"):
            c = [x for x in lst if x[7] == want]
            if c:
                rep = sorted(c, key=lambda x: -int(x[14] or 0))[0]
                break
        if rep is None:
            rep = sorted(lst, key=lambda x: -int(x[14] or 0))[0]
        en = rep[2] or rep[1]

        if (prov, en) in CITY_DROP:
            dropped.append((prov, a2, en))
            continue

        fix = CITY_FIX.get((prov, en))
        if fix:
            cn, en = fix
        else:
            override = CITY_CN_OVERRIDE.get(key)
            if override:
                cn = override
            else:
                cands = []
                for p in lst:
                    for z in cjk(p[3]):
                        z = z.translate(TRAD2SIMP)
                        if z.endswith("市") and len(z) >= 3 and z[:-1] != prov:
                            cands.append((int(p[14] or 0), z[:-1]))
                cn = ""
                if cands:
                    cands.sort(key=lambda x: -x[0])
                    cn = cands[0][1]
        ci = len(cities)
        cities.append((cn, en, PROV_IDX[prov], capitalOf.get(prov) == key))
        # **行政驻地点必须排在本组第一个** —— region::city_seat_point() 取的就是
        # 「该地级下第一个点」, 距离排序全靠它。实测若按 GeoNames 原始顺序,
        # 保定的第一个点会是涿州、邢台会是任县, 距离会差 30~40 km。
        ordered = [rep] + [x for x in lst if x is not rep]
        for p in ordered:
            if p[7] not in KEEP_FCODE:
                continue
            try:
                lat, lon = float(p[4]), float(p[5])
            except ValueError:
                continue
            points.append((lat, lon, ci))

    # ---- 港澳台 (各当作一个「市」, 与省同名)
    for cc, prov, en in (("HK", "香港", "Hong Kong"), ("MO", "澳门", "Macau"),
                         ("TW", "台湾", "Taiwan")):
        lst = [p for p in rows if p[8] == cc]
        if not lst:
            continue
        ci = len(cities)
        cities.append((prov, en, PROV_IDX[prov], True))
        lst = sorted(lst, key=lambda x: (0 if x[7] in ("PPLC", "PPLA") else 1,
                                         -(int(x[14] or 0))))
        for p in lst:
            if p[7] not in KEEP_FCODE:
                continue
            try:
                points.append((float(p[4]), float(p[5]), ci))
            except ValueError:
                pass
    return cities, points, dropped


def emit(cities, points, out_path):
    L = []
    W = L.append
    W("// -----------------------------------------------------------------------------")
    W("// 自动生成文件 —— 请勿手改。")
    W("// 生成工具: tools/gen_admin_tables.py")
    W("// 数据源  : GeoNames cities500 (CC BY 4.0, WGS-84)")
    W("//           https://download.geonames.org/export/dump/cities500.zip")
    W("// 坐标系  : 全表 WGS-84 (与 GPS NMEA 输出、city_coords.inc 一致; 不使用 GCJ-02)")
    W("// -----------------------------------------------------------------------------")
    W("")
    W("struct AdminProv  { const char* shortcn; const char* full; const char* state; };")
    W("struct AdminCity  { const char* cn; const char* en; uint8_t prov; uint8_t flags; };")
    W("struct AdminPoint { float lat; float lon; uint16_t city; };")
    W("struct AdminAlias { const char* alias; uint16_t idx; };")
    W("")
    W("/* 34 个省级行政区: 简称 / 全称 / Radio Browser 的 state 字段 */")
    W("static const AdminProv kAdminProvs[%d] = {" % len(PROVS))
    for short, full, state in PROVS:
        W('  { "%s", "%s", "%s" },' % (short, full, state))
    W("};")
    W("static const int kAdminProvNum = %d;" % len(PROVS))
    W("")
    W("/* 地级行政区 (%d 个, 含省直辖县级行政区)。flags bit0 = 省/自治区/直辖市首府所在地级。 */" % len(cities))
    W("static const AdminCity kAdminCities[%d] = {" % len(cities))
    for cn, en, pv, cap in cities:
        W('  { "%s", "%s", %d, %d },' % (cn, en, pv, 1 if cap else 0))
    W("};")
    W("static const int kAdminCityNum = %d;" % len(cities))
    W("")
    W("/* 行政驻地点 (%d 个): 最近邻 (Voronoi) 判定省/地级 */" % len(points))
    W("static const AdminPoint kAdminPoints[%d] = {" % len(points))
    for lat, lon, ci in points:
        W("  { %.5ff, %.5ff, %d }," % (lat, lon, ci))
    W("};")
    W("static const int kAdminPointNum = %d;" % len(points))
    W("")

    def alias_table(name, items, resolve, comment):
        rows_ = []
        for alias, target in items:
            idx = resolve(target)
            if idx < 0:
                raise SystemExit("别名 %s -> %s 解析失败" % (alias, target))
            rows_.append((alias, idx))
        W("/* %s */" % comment)
        W("static const AdminAlias %s[%d] = {" % (name, len(rows_)))
        for alias, idx in rows_:
            W('  { "%s", %d },' % (alias, idx))
        W("};")
        W("static const int %sNum = %d;" % (name, len(rows_)))
        W("")

    def prov_resolve(t):
        return PROV_IDX.get(t, -1)

    def city_resolve(t):
        for i, c in enumerate(cities):
            if c[0] == t:
                return i
        return -1

    alias_table("kProvAliases", PROV_ALIAS, prov_resolve,
                "省级台名的旧式拼音/英文别名 -> 省索引")
    alias_table("kCityAliases", CITY_ALIAS + [(a, "台湾") for a in TW_ALIAS],
                city_resolve,
                "市级台名的旧式拼音/英文别名 -> 地级索引 (含台湾各县市 -> 台湾)")
    alias_table("kDistrictAliases", DISTRICT_TO_CITY, city_resolve,
                "区县级地名 -> 所属地级索引 (把区县级台归到本市)")
    open(out_path, "w", encoding="utf-8").write("\n".join(L) + "\n")


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    zip_path = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "src", "admin_tables.inc")
    rows = load(zip_path)
    cities, points, dropped = build(rows)
    emit(cities, points, out)
    nocn = [c for c in cities if not c[0]]
    caps = [(PROVS[c[2]][0], c[0]) for c in cities if c[3]]
    sys.stdout.reconfigure(encoding="utf-8")
    print("省 %d / 地级 %d / 行政点 %d" % (len(PROVS), len(cities), len(points)))
    print("丢弃分组 %d 个: %s" % (len(dropped), dropped))
    print("无中文名的地级 %d 个:" % len(nocn))
    for cn, en, pv, _c in nocn:
        print("   %-6s %s" % (PROVS[pv][0], en))
    print("首府标记 %d 个: %s" % (len(caps), " ".join("%s=%s" % (a, b) for a, b in caps)))
    print("输出: %s" % os.path.abspath(out))


if __name__ == "__main__":
    main()
