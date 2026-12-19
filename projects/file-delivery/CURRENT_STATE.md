# File delivery — current state

**Last updated:** 2026-12-18

Accepted: FD001–FD011 (Hongwei, 2026-12-18), with the store's contract (pp-specs STORE.md). FD004 as written: node
alone only when every reader is on the node and updated, their delivery is `first` and the node's reach is direct;
otherwise the HTTPS copy as well (always keeping it was rejected). Readers who come later with an older app see "update
the app to view" until they update.

The dependencies are in (core v7.10.0: the tree code, the card entry, the relay store client; crypto v2.2.0; pp-specs
v1.8.0). The build is one change and one minor ([PHASES.md](PHASES.md)):

| Phase | State |
|-------|-------|
| fd1 | Built: reference version 2 on the wire and in the local row ([WIRE.md](../../modules/delivery/docs/WIRE.md)). |
| fd2 | Built: `NodeRelayStore` (content) over core's store client and transfer, the store port on the node relay's link (`AmpStoreChannelOpener`), and the reach of a relay we hold a registration on (`NodeRelayAccess::StoreReachOf`). It sits beside the HTTPS code rather than behind one "store port with two implementations": whether a common source is worth it is decided with the fetch ladder (fd5). |
| fd3 | Built: this device's bits on our card, the `device_features` notice and the main device writing it (`OwnDeviceFeatures`), a recipient's features (`RecipientRelays::HasFeatures`), and the week lane (FD009). A week-lane family applies a message twice to the same effect: the lane's seen-store keeps ids for hours, so a redelivery days later is applied again. |
| fd4 | Built: the sender's rule (`PlanFileSend`, from the readers' cards and our node relays' usage), the copies of a staged send (`UploadFileCopies`: node alone, or node and HTTPS side by side with the grace), the version 2 fields on the staged record (a finished hold kept for a retry; a retry that falls back to version 1 releases it), and a lane for a large file's node upload beside its HTTPS one. A send not staged (no profile key yet) stays version 1. |
| fd5 | Built: the holders' step (`FetchFromHolders`: each holder in order as our account, checked chunks kept for the next), the ladder (pushed copy; the sender's device for a small file or one with no other place; the holders; the link, never raced), and every version 2 source checked against `blob_id` before it is opened. The holder's first answer waits the store's per-message 8 s, not the 2 s the design names: core's transfer has one timeout for every message. The file offer's places (step 5) come with fd6. |
| fd6 | Built: the `file_ask` and `file_offer` notices on the week lane (`FileAsk`); the asker (`ConversationsHub::AskForFile`: on the person's request, to a sender whose account has bit 1, once a day per file unless the place offered failed) and the places offered kept beside the messages (`FileOfferBook`), the ladder's step 5; the answerer (`FileAskAnswerer`: the device asked, or the main one for a device no longer listed; a reader's ask only, checked as `copy_ask` is; sealed again from the content store; a node in the ask's `can` we hold a registration on, else our HTTPS relay; one re-share per message, reused; 20 re-shares and 500 MB a day, then `busy`). The offered places and the re-shares are kept in memory: after a restart the person may ask again, and a node re-share costs a hold only. A re-share's node hold is not in the row, so fd7's cleanup releases it apart. |
| fd7 | Built: a delete for everyone ends our holds at the row's holders by `blob_id` (any device of ours, from its row) and the message's re-share (a node hold, or the HTTPS link), beside the HTTPS copy's delete; the quota recovery's delete of a relay file ends the holds of our messages whose link it was (read from the rows); a cancelled send and an upload not finished release theirs (fd4). A holder not reachable keeps the hold until it ends. Node quota itself needs no recovery: a node without room is not a holder (rule 2), so the send uses HTTPS. |
| fd8 | Not started. |

This device claims bits 0 and 1 from fd3 on; the change ships only with fd4–fd6 built.
