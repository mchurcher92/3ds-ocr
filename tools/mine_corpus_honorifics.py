"""
Mine natural お〜 / ご〜 honorific prefix usage from the Tatoeba Japanese corpus
using fugashi (UniDic-lite) and cross-reference against JMdict.

Outputs dictionaries/corpus_honorifics.json mapping base word -> "お〜" | "ご〜".
"""

from __future__ import annotations

import bz2
import json
import os
import sqlite3
import sys
from collections import Counter, defaultdict
from typing import Dict, Set

import fugashi
import requests
from jamdict import Jamdict

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, REPO_ROOT)
from japanese_word_meta import _HONORIFIC_SEMANTIC_SHIFT_BLOCKLIST  # noqa: E402

TATOEBA_URL = "https://downloads.tatoeba.org/exports/per_language/jpn/jpn_sentences.tsv.bz2"
CACHE_PATH = os.path.join(
    r"C:\Users\mchur\.gemini\antigravity\brain\97c13ca0-5cc2-4876-a372-2b25a2423d26\scratch",
    "jpn_sentences.tsv.bz2",
)
OUT_PATH = os.path.join(REPO_ROOT, "dictionaries", "corpus_honorifics.json")


def download_tatoeba() -> str:
    os.makedirs(os.path.dirname(CACHE_PATH), exist_ok=True)
    if os.path.isfile(CACHE_PATH) and os.path.getsize(CACHE_PATH) > 100_000:
        print(f"Using cached {CACHE_PATH} ({os.path.getsize(CACHE_PATH):,} bytes)")
        return CACHE_PATH

    print(f"Downloading {TATOEBA_URL} ...")
    sess = requests.Session()
    sess.trust_env = False
    with sess.get(TATOEBA_URL, stream=True, timeout=60) as r:
        r.raise_for_status()
        with open(CACHE_PATH, "wb") as f:
            for chunk in r.iter_content(chunk_size=65536):
                if chunk:
                    f.write(chunk)
    print(f"Downloaded {os.path.getsize(CACHE_PATH):,} bytes to {CACHE_PATH}")
    return CACHE_PATH


def load_jmdict_valid_words() -> Set[str]:
    db_path = Jamdict().db_file
    conn = sqlite3.connect(db_path)
    cur = conn.cursor()
    cur.execute(
        """
        SELECT k.text,
               GROUP_CONCAT(DISTINCT p.text) AS poses,
               GROUP_CONCAT(DISTINCT m.text) AS miscs
        FROM Kanji k
        JOIN Sense s ON s.idseq = k.idseq
        LEFT JOIN pos p ON p.sid = s.ID
        LEFT JOIN misc m ON m.sid = s.ID
        GROUP BY k.text
        """
    )
    valid: Set[str] = set()
    for text, poses, miscs in cur.fetchall():
        if not text:
            continue
        pl = (poses or "").lower()
        ml = (miscs or "").lower()
        if any(t in ml for t in ("archaic", "obsolete", "vulgar", "derogatory")):
            continue
        if any(
            t in pl
            for t in ("noun", "adjectival noun", "adjective (keiyoushi)", "suru")
        ):
            if "pronoun" in pl and "noun (" not in pl:
                continue
            valid.add(text)
    conn.close()
    print(f"Loaded {len(valid):,} valid JMdict headwords")
    return valid


def mine() -> None:
    bz2_path = download_tatoeba()
    valid_words = load_jmdict_valid_words()
    block_hws = {hw for hw, _ in _HONORIFIC_SEMANTIC_SHIFT_BLOCKLIST}

    tagger = fugashi.Tagger()
    counts: Dict[str, Counter] = defaultdict(Counter)
    sent_count = 0

    with bz2.open(bz2_path, "rt", encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) < 3:
                continue
            sent = parts[2]
            sent_count += 1
            if "お" not in sent and "ご" not in sent:
                continue
            toks = list(tagger(sent))
            for i in range(len(toks) - 1):
                prev = toks[i]
                if prev.surface not in ("お", "ご"):
                    continue
                if prev.feature.pos1 != "接頭辞" or prev.feature.lemma != "御":
                    continue
                cur = toks[i + 1]
                pos1 = cur.feature.pos1 or ""
                pos2 = cur.feature.pos2 or ""
                pos3 = cur.feature.pos3 or ""
                if pos1 not in ("名詞", "形状詞", "形容詞"):
                    continue
                if pos2 in ("固有名詞", "数詞", "代名詞") or "非自立可能" in pos2:
                    continue
                if pos3 == "人名":
                    continue
                surf = cur.surface
                if not surf:
                    continue
                if len(surf) == 1 and "\u3041" <= surf <= "\u3096":
                    continue
                if surf in block_hws or surf not in valid_words:
                    continue
                pref = "お〜" if prev.surface == "お" else "ご〜"
                counts[surf][pref] += 1

    out: Dict[str, str] = {}
    for word, cnt in sorted(counts.items()):
        total = sum(cnt.values())
        if total < 3:
            continue
        pref, pcnt = cnt.most_common(1)[0]
        if pcnt / total >= 0.85:
            out[word] = pref

    os.makedirs(os.path.dirname(OUT_PATH), exist_ok=True)
    with open(OUT_PATH, "w", encoding="utf-8") as f:
        json.dump(out, f, ensure_ascii=False, indent=2, sort_keys=True)
        f.write("\n")

    o_cnt = sum(1 for v in out.values() if v == "お〜")
    go_cnt = sum(1 for v in out.values() if v == "ご〜")
    print(f"Processed {sent_count:,} sentences -> {len(out):,} words (お〜={o_cnt}, ご〜={go_cnt})")
    print("Sample お〜:", [k for k, v in out.items() if v == "お〜"][:25])
    print("Sample ご〜:", [k for k, v in out.items() if v == "ご〜"][:25])


if __name__ == "__main__":
    mine()
