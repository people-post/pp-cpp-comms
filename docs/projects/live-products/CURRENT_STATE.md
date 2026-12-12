# Live products — current state

**Updated:** 2026-12-12  
**Phase:** accepted (Hongwei, 2026-12-11), LP001–LP005 and the five open questions on their defaults. P1 (the
surface and `LiveHost`) and P2 (signals inside the session) built 2026-12-11; next P3, then P4, P5, one PR each
([PHASES.md](PHASES.md)).

Ordering: [PHASES.md](PHASES.md). Why: [DECISIONS.md](DECISIONS.md).

## Now

1. **The design.** Proposed and revised 2026-12-11 (the media plane's split and the doorway's routing, signed in-band
   signals, identity keys on `Admit`, resends only to who lacks the epoch, machine 4 with its takes, probe and pick),
   accepted the same day. The Status lines of LS001's settled question 1 and LS009's machine 4 say so.
2. **The build**: P1 built (the host, the surface, the doorway's routing by namespace); P2 built (`LiveInBand`: signed
   signals on data channel 15, the seat a link names, the lab's live mode and C11–C13); P3 next.
3. **Joining in band** built 2026-12-12 (DESIGN § Joining in band, LP002 amended): a newcomer's identity key and signed
   join ask, heard from sequence 1 once the relay announces its stream; the product admits or refuses
   (`JoinAsked`, `AdmitJoiner`, `RefuseJoiner`), and asking goes both ways. C14 in the lab. `UnaskedJoiners` after.
4. **Heard while idle** built 2026-12-12 (DESIGN § Heard while idle): windows of 0 are off, data frames count as
   heard, and one keepalive rule for every session (an empty channel-15 message after a third of the quiet window
   with nothing sent).
5. **A host's own relay** built 2026-12-12 (DESIGN § Joining in band): a link may name a member's own relay; that
   member seats there locally and hears its newcomers. C15 in the lab.
