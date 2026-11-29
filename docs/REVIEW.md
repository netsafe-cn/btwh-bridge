# Review

Why this exists: 1.0.0 shipped with a default build config naming a retired toolchain, and the
whole suite was green. No test could have caught it - a test asserts what the code does, and this
was a fact about the machine the code was compiled on. Reviews catch that class of error: not
"does this function work" but "is the thing we are claiming actually true".

## Three kinds, three moments

| Kind | When | Artifact |
|---|---|---|
| **Change review** | every pull request | the PR body answers four questions (below) |
| **Release review** | before a tag | the checklist in [`RELEASING.md`](RELEASING.md) §3 |
| **Periodic review** | monthly, and before any minor or major version | `docs/reviews/YYYY-MM-DD.md` |

The periodic one is the adversarial read: the whole tree, the claims in the docs against the
evidence in the tests, the open risks against what is actually being promised.

## The four questions a change answers

1. What does this change make true that was not true before?
2. What would prove it, and did that run - or is it "should"?
3. What else touches this, and what did that other thing do?
4. If it is wrong, how does it fail: loudly, or as plausible-looking wrong numbers?

Question 4 is the one that has earned its place. Three of the defects found in this project -
the reversed fault sub-command, the temperature filler bytes decoding to 256.8 ℃, and a WiFi
password being cleared because a form field was empty - all failed silently.

## Method, in the order that finds things

1. **Evidence over statement.** Open the file, run the command, read the log. A review that
   accepts "it works" is a review of the sentence, not the software.
2. **Claims against artifacts.** Every number in a document is checked until it either matches
   something measurable or is marked as an estimate.
3. **The parts nobody exercises.** Untested branches, CI steps that have never run, docs describing
   a path no one takes. These are where the next failure lives.
4. Mark each finding **verified** or **suspected**, with the check that would settle it.
5. Every finding gets a disposition: **fix now**, **accepted** (with the reason), or **deferred**
   (with the version it lands in). A finding with no disposition is a wish.

## What this cannot do

One maintainer means one signature. GitHub's branch protection here requires **zero approvals** on
purpose: requiring one would produce a fake approval clicked by the same person, and a fake control
is worse than an absent one, because it stops people looking.

So the review's value is not authorisation. It is a second reading with a different question, and
a written record that survives the session. The record is the institution - not the approval.

## Records

`docs/reviews/YYYY-MM-DD.md`, one per review, kept forever. They are not edited afterwards; a
finding that was wrong is corrected by the next review saying so.
