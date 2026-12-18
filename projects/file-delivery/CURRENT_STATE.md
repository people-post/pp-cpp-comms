# File delivery — current state

**Last updated:** 2026-12-18

Accepted: FD001–FD011 (Hongwei, 2026-12-18), with the store's contract (pp-specs STORE.md). FD004 as written: node
alone only when every reader is on the node and updated, their delivery is `first` and the node's reach is direct;
otherwise the HTTPS copy as well (always keeping it was rejected). Readers who come later with an older app see "update
the app to view" until they update.

Nothing is built. The build starts after its dependencies, in order: crypto's SHA-256, core's tree code, the card entry,
the relay store client and its vectors; then this project ([PHASES.md](PHASES.md)) beside the node's side, then the app.
