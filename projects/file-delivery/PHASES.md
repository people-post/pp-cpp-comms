# File delivery — phases

Nothing starts until the decisions are accepted and pp-specs FILES.md is merged. One branch and one PR for the
project, a commit per step.

| Step | What | Needs |
|------|------|-------|
| fd1 | The fetch handle: derive token and `fetch_id` per relay, against the contract's vectors | FILES.md vectors |
| fd2 | A file store port in `content` with two implementations: the HTTPS relay's (today's code behind it) and a node relay's (control calls over the relay transport, bytes on `/pp/relay-file/1.0.0`, resume at `received_bytes`) | fd1; the node serving the calls |
| fd3 | Device features: our bits, the `device_features` notice, the main device writing the entry, reading a recipient's features | core's `device_features` entry |
| fd4 | The sender's rule and the uploads (node alone, node and HTTPS, the grace) | fd2, fd3 |
| fd5 | The fetch ladder with the node step | fd2 |
| fd6 | The file ask and offer, the offered places kept beside messages, the limits | fd3, fd5 |
| fd7 | Cleanup and quota recovery over node copies | fd2 |
| fd8 | The lab: a node relay on the simulator, old and new apps side by side, a node off, a replaced phone | fd4–fd7 |
