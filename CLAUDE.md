# Air Suspension App — Claude entry point

ESP32 air-bag controller firmware (`ESP32_Air_Suspension.ino`) and its phone app
(`index.html`, `app.js`, `style.css`). Hardware and pin plan: [Hardware_Specs.md](Hardware_Specs.md).

The fuller working agreement with Paul lives in his private house repo's `CLAUDE.md`. The one
rule restated here applies to every agent that talks to him from this repo.

## How every chat reply to Paul looks (house rule, Sun 2026-12-06)

Chat cannot colour text, so **the emoji is the colour, and one emoji always means one thing**.
The master copy is in the house repo; change it there first, then here.

1. **Result first.** Line one is the outcome in one bold sentence, led by its status mark.
2. **Four status marks, and only these:** ✅ done / worked / checked · ⚠️ heads-up, needs a
   look · ❌ failed / broken · ⏳ waiting / scheduled / still running. A bullet that reports a
   result starts with its mark.
3. **Each section is a `###` heading with its fixed emoji**, used in this order, and only the
   ones the reply needs:

   | Section | Heading | Shape |
   |---|---|---|
   | What was found | `### 🔎 What I found` | bullets |
   | What was changed | `### 🛠️ What I changed` | bullets |
   | A schedule or timeline | `### 🕐 Schedule` | table, time in the first column |
   | Things to know | `### 💡 Things to know` | bullets |
   | Anything Paul must do | `### 👉 For you` | numbered list, or the one line "Nothing to do" |
   | Where it was written down | `### 📒 Noted` | one line: the doc that now holds it |
   | What happens next | `### ⏭️ Next` | one or two lines |

   **No sync summary.** What was flashed or deployed and which checks passed are not reported;
   the ✅ first line covers it. Only a failure or a surprise is said, as one ⚠️ or ❌ bullet.
   A reply that changed something ends on 👉 For you, 📒 Noted, ⏭️ Next.

4. **Bullets:** a bold lead of 2–4 words, then one or two lines. No bullet runs past three lines.
5. **A table for anything with a time, one row per device, or a before / after.** Never a table
   for two items.
6. **One emoji per heading or bullet, at its start.** Never inside a sentence, never two
   together, never as decoration. A section that is not in the table gets a plain heading.
7. **Short stays short.** A one- or two-sentence answer is plain text with at most one status
   mark and no headings. A check-in that found nothing wrong is one ✅ line.
8. **Scope:** chat replies, check-ins and scheduled-task reports. Commit and PR text keep their
   own style.
