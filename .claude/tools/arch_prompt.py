#!/usr/bin/env python3
"""UserPromptSubmit: when the owner asks how something should be built, remind the lead to answer as an architect.

Owner 10-30: «ты часто просто выкидываешь идею, которая может быть не лучшая по архитектуре … я всё время на неё
опираюсь». The brief check in agent_guard.py («## Архитектура») covers what reaches an agent; this covers the chat
answer, which no tool call guards. It fires only on design questions, so it costs nothing on routine messages.
"""
import json
import re
import sys

DESIGN = re.compile(
    r"архитектур|как (лучше |правильно )?(сделать|устроить|реализовать|хранить)|где (должн|жить)|"
    r"должн[аоыя]? (ли |быть )|движ(ок|ке) или|скрипт(ах|ы)? или|ассет(ом)?\?|хардкод|как (это )?делает ue|паттерн|"
    r"какой (подход|вариант)|почему так|лучше ли",
    re.I)

REMINDER = (
    "[arch_prompt] Вопрос про устройство. Владелец опирается на ответ как на решение (10-30), поэтому ответ должен "
    "быть решением, а не первой идеей: 1) Эталон: для кода — какой паттерн C++ (Core Guidelines, RAII, владение, DOD) "
    "здесь правильный; для вида и техник рендера — как это сделано у UE/AAA (проверено, а не по памяти); "
    "2) Варианты: что ещё возможно и почему отброшено; 3) Выбор и чем он платит (мс, МБ). Если эталон не проверен — "
    "назвать ответ «набросок» и запустить разбор, не выдавать идею за решение.")

# Owner 12-01: «когда я ставлю непонятную задачу, ты обязан спросить, что именно и как должно выглядеть».
TASK = re.compile(r"сделай|сделать|надо|нужно|хочу|добав|почин|исправ|улучш|переделай|доделай|чтобы|лучше|как в ", re.I)
MEASURED = re.compile(r"\.scn|\d")
GOAL = (
    "[goal] Похоже на задачу без измеримой цели. Прежде чем запускать агента или писать дизайн, спроси владельца "
    "через AskUserQuestion то, чего нет в сообщении: что именно должно быть видно; сцена и проход камеры; эталон "
    "(кадр, ролик, игра); число и порог; что НЕ входит. Варианты ответов предложи сам. Если задача уже ясна "
    "(точный баг, точная правка) — напиши одной строкой, как ты её понял, и делай.")


def main():
    try:
        prompt = json.loads(sys.stdin.buffer.read().decode("utf-8")).get("prompt", "")  # the hook sends UTF-8; Windows stdin is cp1251
    except (ValueError, OSError):
        return
    if prompt.startswith("continue (auto"):
        return
    notes = [REMINDER] if DESIGN.search(prompt) else []
    if TASK.search(prompt) and not MEASURED.search(prompt):
        notes.append(GOAL)
    if notes:
        out = {"hookSpecificOutput": {"hookEventName": "UserPromptSubmit", "additionalContext": " ".join(notes)}}
        sys.stdout.buffer.write(json.dumps(out, ensure_ascii=False).encode("utf-8"))  # Windows stdout is cp1251


if __name__ == "__main__":
    main()
