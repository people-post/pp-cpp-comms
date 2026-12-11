# Live products — current state

**Updated:** 2026-12-11  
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
3. **Joining in band** waits for the relay's publisher announcements (pp-cpp-mesh 13.5, LP002 amended): once a
   pp-cpp-mesh tag carries them and the pins move, the session subscribes each announced stream, repairs its signal
   channel from sequence 1, and the simulator's relay announces as the mesh's does.
