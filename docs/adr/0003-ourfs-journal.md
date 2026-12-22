# 0003 Publish OurFS v7 transactions through the redo journal

The journal stages complete redo records and synchronizes them before publishing a committed transaction. Replay applies the committed records to their home blocks, synchronizes those changes and clears the journal. A publication failure with uncertain durability requires recovery before further writes.

Reflink extents can have multiple references. Path-copy updates publish the new extent references and allocation changes together. Reclamation must preserve any extent still referenced by live files or snapshots. Use the abrupt-stop regressions and offline fsck to check the ordering and data hashes.
