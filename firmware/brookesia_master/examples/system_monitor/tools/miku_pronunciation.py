# -*- coding: utf-8 -*-
"""Chinese polyphone fixes for the local Miku (GSV-TTS-Lite) frontend.

GSV-TTS-Lite feeds Chinese text through pypinyin before synthesis. pypinyin's
built-in phrase table is good, but it misses or defaults a number of everyday
words with non-default readings:

    新曲 -> xīn qū (should be xīn qǔ, as in 歌曲)
    主题曲 / 单曲 / 曲风 -> qū instead of qǔ
    重来 / 重写 -> zhòng instead of chóng
    踏实 -> tà shí instead of tā shi
    说客 -> shuō kè instead of shuì kè

Two mechanisms are used:

1. ``ZH_PRONUNCIATION_OVERRIDES`` and the song/music words in
   ``QU3_WORDS`` register phrase pinyin with pypinyin. This keeps the original
   characters for BERT features while fixing the phones sent to the model.
2. ``ZH_HOMOPHONE_REPLACEMENTS`` covers words jieba splits into single
   characters in context (a pypinyin phrase entry cannot match across tokens),
   plus 曲 = qǔ compounds such as ``曲作者`` whose tokens also split. The word
   is replaced in the private text sent to TTS with an unambiguous homophone
   (for example ``重来`` -> ``崇来``, ``曲作者`` -> ``取作者``). The board still
   receives and displays the original reply.

Add future corrections to the tables below. Values are tone-numbered pinyin
(tone 5 = neutral), one syllable per Chinese character.
"""

from __future__ import annotations

import re

# Whole-word homophone rewrites for words jieba splits apart, which prevents a
# pypinyin phrase entry from matching. Each replacement has the exact target
# reading; the board/logs keep the original text.
ZH_HOMOPHONE_REPLACEMENTS: dict[str, str] = {
    "重来": "崇来",       # chong2 lai2
    "重做": "崇做",       # chong2 zuo4
    "还钱": "环钱",       # huan2 qian2
    "还书": "环书",       # huan2 shu1
    "姓曾": "姓增",       # xing4 zeng1
    "姓单": "姓善",       # xing4 shan4
    "空档期": "控档期",   # kong4 dang4 qi1
    "转帖": "转铁",       # zhuan3 tie3
    "系扣子": "寄扣子",   # ji4 kou4 zi5
    "系围裙": "寄围裙",   # ji4 wei2 qun2
    "系领带": "寄领带",   # ji4 ling3 dai4
    "系好领带": "寄好领带",  # ji4 hao3 ling3 dai4
    "系好鞋带": "寄好鞋带",  # ji4 hao3 xie2 dai4
    "系好安全带": "寄好安全带",  # ji4 hao3 an1 quan2 dai4
    "系红领巾": "寄红领巾",  # ji4 hong2 ling3 jin1
    "会稽": "快稽",       # kuai4 ji1
    "说项": "税项",       # shui4 xiang4
    "曲院风荷": "区院风荷",  # qu1 yuan4 feng1 he2
    "炮羊肉": "袍羊肉",   # pao2 yang2 rou4
    # 曲 = qǔ where jieba splits off the final/leading 曲 token
    "曲选": "取选",       # qu3 xuan3
    "曲作者": "取作者",   # qu3 zuo4 zhe3
    "曲作家": "取作家",   # qu3 zuo4 jia1
    "背景曲": "背景取",   # bei4 jing3 qu3
    "主打曲": "主打取",   # zhu3 da3 qu3
    "推广曲": "推广取",   # tui1 guang3 qu3
    "宣传曲": "宣传取",   # xuan1 chuan2 qu3
    "代表曲": "代表取",   # dai4 biao3 qu3
    "原创曲": "原创取",   # yuan2 chuang4 qu3
    "伴奏曲": "伴奏取",   # ban4 zou4 qu3
    # jiāo = teach, chéng = fill a bowl, bó = Poisson, nián = sticky
    "教课": "交课",       # jiao1 ke4
    "教唱": "交唱",       # jiao1 chang4
    "盛汤": "成汤",       # cheng2 tang1
    "盛满": "成满",       # cheng2 man3
    "盛水": "成水",       # cheng2 shui3
    "盛菜": "成菜",       # cheng2 cai4
    "盛粥": "成粥",       # cheng2 zhou1
    "盛酒": "成酒",       # cheng2 jiu3
    "泊松": "博松",       # bo2 song1
    "粘膜": "黏膜",       # nian2 mo2
    "粘液": "黏液",       # nian2 ye4
    "发粘": "发黏",       # fa1 nian2
    "很粘": "很黏",       # hen3 nian2
    "太粘": "太黏",       # tai4 nian2
    "好粘": "好黏",       # hao3 nian2
    "变粘": "变黏",       # bian4 nian2
    "粘人": "黏人",       # nian2 ren2
    "粘手": "黏手",       # nian2 shou3
    "粘牙": "黏牙",       # nian2 ya2
    "粘糊": "黏糊",       # nian2 hu5
    "粘乎乎": "黏乎乎",   # nian2 hu1 hu1
    "粘腻": "黏腻",       # nian2 ni4
    "粘性": "黏性",       # nian2 xing4
    "粘稠": "黏稠",       # nian2 chou2
}

# Phrase -> tone-numbered pinyin. Keep one syllable per character.
ZH_PRONUNCIATION_OVERRIDES: dict[str, str] = {
    # Neutral-tone output used by the 黏 (nián) rewrites below
    "黏糊": "nian2 hu5",
    # 重 (chóng = again; zhòng = heavy) and 行 (háng = trade/line)
    "重写": "chong2 xie3",
    "重装": "chong2 zhuang1",
    "重试": "chong2 shi4",
    "重启": "chong2 qi3",
    "重修": "chong2 xiu1",
    "重开": "chong2 kai1",
    "重聚": "chong2 ju4",
    "重游": "chong2 you2",
    "重逢": "chong2 feng2",
    "各行其是": "ge4 hang2 qi2 shi4",
    "各行各业": "ge4 hang2 ge4 ye4",
    "行家里手": "hang2 jia1 li3 shou3",
    # 还 (hái = still; huán = return)
    "还款": "huan2 kuan3",
    "还贷": "huan2 dai4",
    "还清": "huan2 qing1",
    "还债": "huan2 zhai4",
    # 大 / 曾 / 供 / 冠
    "大夫": "dai4 fu5",
    "曾孙": "zeng1 sun1",
    "供述": "gong4 shu4",
    "冠亚军": "guan4 ya4 jun1",
    "名冠": "ming2 guan4",
    # 卷 / 空 / 散
    "卷子": "juan4 zi5",
    "空档": "kong4 dang4",
    "散发": "san4 fa1",
    # 舍 (shè = dormitory)
    "舍友": "she4 you3",
    "舍长": "she4 zhang3",
    # 发帖 / 系 (jì = fasten)
    "发帖": "fa1 tie3",
    "跟帖": "gen1 tie3",
    "回帖": "hui2 tie3",
    "删帖": "shan1 tie3",
    "系鞋带": "ji4 xie2 dai4",
    # 朝 / 晕 / 露
    "朝鲜": "chao2 xian3",
    "朝鲜族": "chao2 xian3 zu2",
    "晕机": "yun4 ji1",
    "眩晕": "xuan4 yun4",
    "露面": "lou4 mian4",
    "抛头露面": "pao1 tou2 lou4 mian4",
    # 转 / 喝 / 哄 / 混
    "转动": "zhuan4 dong4",
    "大喝一声": "da4 he4 yi1 sheng1",
    "一哄而起": "yi1 hong4 er2 qi3",
    "一哄而上": "yi1 hong4 er2 shang4",
    "混水摸鱼": "hun2 shui3 mo1 yu2",
    "混蛋": "hun2 dan4",
    "混球": "hun2 qiu2",
    # 假 / 麻 / 累 / 蒙 / 朴 / 悄 / 圈 / 掉 / 说 / 踏 / 挑
    "假发": "jia3 fa4",
    "麻将": "ma2 jiang4",
    "硕果累累": "shuo4 guo3 lei2 lei2",
    "罪行累累": "zui4 xing2 lei3 lei3",
    "负债累累": "fu4 zhai4 lei3 lei3",
    "蒙古": "meng3 gu3",
    "内蒙古": "nei4 meng3 gu3",
    "蒙古包": "meng3 gu3 bao1",
    "蒙古族": "meng3 gu3 zu2",
    "质朴": "zhi4 pu3",
    "朴树": "po4 shu4",
    "悄无声息": "qiao3 wu2 sheng1 xi1",
    "猪圈": "zhu1 juan4",
    "圈养": "juan4 yang3",
    "圈肥": "juan4 fei2",
    "圈牢": "juan4 lao2",
    "掉色": "diao4 shai3",
    "说客": "shui4 ke4",
    "踏实": "ta1 shi5",
    "挑灯": "tiao1 deng1",
    # 削 / 咽 / 饮 / 轴 / 栅
    "削苹果": "xiao1 ping2 guo3",
    "鼻咽": "bi2 yan1",
    "饮马": "yin4 ma3",
    "饮牛": "yin4 niu2",
    "轴子": "zhou4 zi5",
    "大轴子": "da4 zhou4 zi5",
    "光栅": "guang1 zha4",
    # 作 (zuō / zuó) / 钉 / 恶 / 浆 / 勒 / 铺 / 抹 / 磨
    "作揖": "zuo1 yi1",
    "作料": "zuo2 liao5",
    "作践": "zuo2 jian5",
    "作弄": "zuo1 nong4",
    "作呕": "zuo1 ou3",
    "作祟": "zuo1 sui4",
    "钉鞋": "ding4 xie2",
    "恶心": "e3 xin5",
    "浆糊": "jiang4 hu5",
    "浆子": "jiang4 zi5",
    "浆洗": "jiang3 xi3",
    "上浆": "shang4 jiang4",
    "勒马": "le4 ma3",
    "铺开": "pu1 kai1",
    "抹脸": "ma1 lian3",
    "磨豆腐": "mo4 dou4 fu5",
    # 曲 = qū (bent/place) words pypinyin defaults to qǔ
    "曲水": "qu1 shui3",
    "曲水流觞": "qu1 shui3 liu2 shang1",
    "曲江": "qu1 jiang1",
    "曲池": "qu1 chi2",
    # Surnames / place / TCM / food readings
    "单县": "shan4 xian4",
    "黄柏": "huang2 bo4",
    "薄荷": "bo4 he5",
}

# Every word below uses 曲 = qǔ (song/tune/music). Most are installed as
# pypinyin phrase entries; the few jieba splits are in the replacement table.
QU3_WORDS: tuple[str, ...] = (
    "歌曲", "舞曲", "乐曲", "戏曲", "插曲", "配曲", "编曲", "谱曲", "作曲",
    "词曲", "元曲", "散曲", "北曲", "南曲", "曲艺", "曲牌", "曲剧", "曲式",
    "曲风", "曲目", "曲库", "曲单", "曲名", "曲集", "曲选", "曲调", "曲谱",
    "曲子", "曲儿", "曲终人散", "曲终", "曲高和寡", "曲作者", "曲作家",
    "新曲", "小曲", "名曲", "金曲", "神曲", "单曲循环", "单曲", "主题曲",
    "片头曲", "片尾曲", "背景曲", "主打曲", "推广曲", "宣传曲",
    "成名曲", "代表曲", "原创曲", "伴奏曲", "进行曲", "圆舞曲", "小夜曲",
    "奏鸣曲", "交响曲", "协奏曲", "幻想曲", "狂想曲", "变奏曲", "摇篮曲",
    "叙事曲", "练习曲", "前奏曲", "间奏曲", "回旋曲", "随想曲", "谐谑曲",
    "独奏曲", "合唱曲", "合奏曲", "流行曲", "钢琴曲", "小提琴曲", "民乐曲",
    "古琴曲", "古筝曲", "二胡曲", "独唱曲", "组曲", "序曲", "终曲", "夜曲",
    "套曲", "一曲",
)

_REWRITE_PATTERN = re.compile(
    "|".join(
        re.escape(word)
        for word in sorted(ZH_HOMOPHONE_REPLACEMENTS, key=len, reverse=True)
    )
)
_PRONUNCIATION_INSTALLED = False


def apply_zh_tts_overrides(text: str) -> str:
    """Return a TTS-only copy of *text* with split tricky words made unambiguous."""
    if not text:
        return text
    return _REWRITE_PATTERN.sub(
        lambda match: ZH_HOMOPHONE_REPLACEMENTS[match.group(0)], text
    )


def install_zh_pronunciation_overrides() -> int:
    """Register the phrase dictionary with pypinyin once; return entry count."""
    global _PRONUNCIATION_INSTALLED
    if _PRONUNCIATION_INSTALLED:
        return len(ZH_PRONUNCIATION_OVERRIDES) + len(QU3_WORDS)

    from pypinyin import Style, lazy_pinyin, load_phrases_dict
    from pypinyin.contrib.tone_convert import tone3_to_tone

    phrases: dict[str, list[list[str]]] = {}
    for word, tone3 in ZH_PRONUNCIATION_OVERRIDES.items():
        syllables = tone3.split()
        if len(syllables) != len(word):
            raise ValueError(
                f"pronunciation override syllable count mismatch for {word}: {tone3}"
            )
        phrases[word] = [[tone3_to_tone(syllable)] for syllable in syllables]
    for word in QU3_WORDS:
        # Keep pypinyin's reading for the other characters (乐 = yuè, 和 = hè,
        # etc.) and only force each 曲 in the word to qǔ.
        syllables = lazy_pinyin(
            word, style=Style.TONE3, neutral_tone_with_five=True
        )
        if len(syllables) != len(word):
            raise ValueError(
                f"qǔ word syllable count mismatch for {word}: {syllables}"
            )
        syllables = [
            "qu3" if ch == "曲" else syllable
            for ch, syllable in zip(word, syllables)
        ]
        phrases[word] = [[tone3_to_tone(syllable)] for syllable in syllables]
    load_phrases_dict(phrases)
    _PRONUNCIATION_INSTALLED = True
    return len(phrases)
