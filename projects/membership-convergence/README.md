# Membership convergence

Every device in a group, and every device in a group's call, ends up agreeing on who is in it, and the call's screen
and its audio always agree. A mismatch is noticed cheaply and healed; nobody is dropped on a stale copy, silently.

It starts from a field report: in a 7-person group call one member was heard only by the group's owner, and nobody,
the owner included, saw her in the call ([DESIGN § The field case](DESIGN.md#the-field-case)).

| File | What |
|------|------|
| [DESIGN.md](DESIGN.md) | The field case, how the code produced it, the principle, a guest's removal and the key, the test bed |
| [DECISIONS.md](DECISIONS.md) | MC001–MC006 (accepted 2026-12-12), MC007 (accepted 2026-12-21) |
| [PHASES.md](PHASES.md) | Test bed first, then one phase per decision group |
| [CURRENT_STATE.md](CURRENT_STATE.md) | Where it stands |

Modules: `conversation` (the group's member list: the owner's signed statement and the signed changes on top,
[G012](../group-chat/DECISIONS.md#g012--owner-signed-roster-statement-any-online-member-can-relay-it), [G018](../group-chat/DECISIONS.md#g018--members-and-admins-sign-roster-changes-on-top-of-the-owners-statement)),
`calls` (the call's participants, its key, its guests), `live` (per-participant liveness, the hop's streams).
