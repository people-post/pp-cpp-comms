# File delivery — phases

Nothing starts until the decisions are accepted and pp-specs STORE.md is merged. One branch and one PR for the
project, a commit per step.

| Step | What | Needs |
|------|------|-------|
| fd1 | Reference version 2 in the ChatPayload codec (encode, decode, keep-as-received for an unknown seal or critical entry), its layout in `modules/delivery/docs/WIRE.md`, vectors | — |
| fd2 | A store port in `content` with two implementations: the HTTPS relay's (today's code behind it) and a node relay's (the store's calls over the relay transport, chunks checked against the tree as they arrive, resume) | STORE.md; the node serving it |
| fd3 | Device features: our bits, the `device_features` notice, the main device writing the entry, reading a recipient's features | core's `device_features` entry |
| fd4 | The sender's rule and the uploads (node alone, node and HTTPS, the grace) | fd2, fd3 |
| fd5 | The fetch ladder with the node step | fd2 |
| fd6 | The file ask and offer, the offered places kept beside messages, the limits | fd3, fd5 |
| fd7 | Cleanup and quota recovery over node copies | fd2 |
| fd8 | The lab: a node relay on the simulator, old and new apps side by side, a node off, a replaced phone | fd4–fd7 |
