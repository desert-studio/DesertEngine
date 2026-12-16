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
MEASURED = re.compile(r"\.scn\b|\d")
GOAL = (
    "[goal] Похоже на задачу без измеримой цели. Владелец 12-04: лид ведёт сам. Напиши цель сам (навык desert-engine-lead, «Цель»): что видно, сцена и проход камеры, эталон, число и порог, что НЕ входит; владельцу — одна строка «понял так», и сразу запуск. AskUserQuestion — только про то, что видит игрок и нельзя вывести.")

# Owner 12-16: «почему ты безынициативный?» - a repeated pain becomes a PAINS line in the same turn.
PAIN = re.compile(r"почему ты (не|без)|почему (опять|снова|долго)|опять|снова|\bсам\b|самостоят|безынициатив|не забудь", re.I)
PAIN_NOTE = ("[pains] Похоже на боль владельца: в этом же ходе строка в .claude/PAINS.md (цитата → следующее действие); "
             "боль, сказанная второй раз, закрывается механизмом (хук, скрипт, сценарий), а не обещанием.")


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
    if PAIN.search(prompt):
        notes.append(PAIN_NOTE)
    if notes:
        out = {"hookSpecificOutput": {"hookEventName": "UserPromptSubmit", "additionalContext": " ".join(notes)}}
        sys.stdout.buffer.write(json.dumps(out, ensure_ascii=False).encode("utf-8"))  # Windows stdout is cp1251


if __name__ == "__main__":
    main()
