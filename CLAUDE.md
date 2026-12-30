# Air Suspension App — Claude entry point

ESP32 air-bag controller firmware (`ESP32_Air_Suspension.ino`) and its phone app
(`index.html`, `app.js`, `style.css`). Hardware and pin plan: [Hardware_Specs.md](Hardware_Specs.md).

The fuller working agreement with Paul lives in his private house repo's `CLAUDE.md`. The
rules restated here apply to every agent that talks to him from this repo.

## Found something broken? Fix it in the same turn (house rule, Wed 2026-12-23)

An obvious bug met while doing other work is the agent's to fix and test without being asked, and one
line tells Paul; look for the same mistake elsewhere too. If the fix is a real choice, costs money,
deletes data or takes something away, or changes how the air bags fill or dump, ask right then with a
multiple-choice question. Never end on "not fixed" or "say so if you want it".

## Draw it (house rule, Tue 2026-12-29)

Questions are multiple choice, the recommended option first, each option explained. **Every choice, rule or process also gets a small
flowchart in plain words**: in the question pop-up each option's `preview` shows its own, in chat a code block. Numbers over time get a
chart. A drawing does not count towards the ten lines below. Skip only when nothing can be drawn.

## How every chat reply to Paul looks (house rule, Sun 2026-12-06)

Chat cannot colour text, so **the emoji is the colour, and one emoji always means one thing**.
The master copy is in the house repo; change it there first, then here.

1. **Result first, said once.** Line one is the outcome in one bold sentence, led by its
   status mark. Nothing below repeats it: no section that restates what was done.
2. **Four status marks, and only these:** ✅ done / worked / checked · ⚠️ heads-up, needs a
   look · ❌ failed / broken · ⏳ waiting / scheduled / still running. A bullet that reports a
   result starts with its mark.
3. **About 10 lines, whole reply.** Longer only when he asks for detail or something failed.
4. **A middle section only when it adds something line one does not hold**, as a `###` heading
   with its fixed emoji, at most three bullets each:

   | Section | Heading | Use it for |
   |---|---|---|
   | What was found | `### 🔎 What I found` | findings he asked for |
   | What was changed | `### 🛠️ What I changed` | changes line one could not carry |
   | A schedule or timeline | `### 🕐 Schedule` | a table, time in the first column |
   | Background | `### 💡 Things to know` | **at most two one-line bullets**, each a warning or something that changes what he does or decides. Never how it was done or what was checked |

5. **The ending is two plain lines, no headings:**
   - `📒 Noted:` the doc that now holds it, by name. No file lists, no PR numbers. Left
     out when nothing was written down.
   - `👉 Next:` **one line that is both "for you" and "what's next"**: his step if there is
     one, else what happens next, else `nothing for you`. Always present on a reply that
     changed something. Several steps for him become a short numbered list under it.
6. **No sync summary.** What was flashed or deployed and which checks passed is said only when it
   failed or surprised, as one ⚠️ or ❌ bullet.
7. **Bullets:** a bold lead of 2–4 words, then one line, two at most. A table only for times,
   one row per device, or a before / after; never for two items.
8. **One emoji per heading or line, at its start.** Never inside a sentence, never two
   together, never as decoration.
9. **Short stays short.** A one- or two-sentence answer is plain text with at most one status
   mark, no headings and no ending lines. A check-in that found nothing wrong is one ✅ line.
10. **Scope:** chat replies, check-ins and scheduled-task reports. Commit and PR text keep their
   own style.
