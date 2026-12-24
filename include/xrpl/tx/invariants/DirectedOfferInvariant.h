#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/XRPAmount.h>

#include <map>

namespace xrpl {

/**
 * One DirectedOffer or DirectedOfferCounter entry a transaction touched.
 */
struct DirectedOfferChange
{
    /**
     * The entry before the transaction; null when the transaction created it.
     */
    SLE::const_pointer before;

    /**
     * The entry as the transaction left it. For a deleted entry this is the
     * erased SLE, whose fields may have been written before the erase, so its
     * values say nothing about what was stored.
     */
    SLE::const_pointer after;

    /**
     * Whether the transaction erased the entry.
     */
    bool isDelete = false;
};

/**
 * Touched entries keyed by ledger index.
 */
using DirectedOfferChangeMap = std::map<UInt256, DirectedOfferChange>;

/**
 * The DirectedOffer and DirectedOfferCounter entries one transaction created,
 * modified or deleted.
 *
 * Shared by ValidDirectedOffer and by the transaction-specific checks of the
 * four DirectedOffer transactors. Entries are keyed by ledger index and a
 * repeated visit overwrites the earlier one, so visiting the same set of
 * entries twice leaves the same state as visiting it once.
 */
class DirectedOfferChanges
{
private:
    DirectedOfferChangeMap offers_;
    DirectedOfferChangeMap counters_;

public:
    /**
     * Record @p after if it is a DirectedOffer or a DirectedOfferCounter;
     * ignore every other entry type.
     *
     * @param isDelete Whether the entry was erased.
     * @param before The entry before the transaction, null if created.
     * @param after The entry after the transaction; never null.
     */
    void
    visit(bool isDelete, SLE::ConstRef before, SLE::ConstRef after);

    /**
     * The DirectedOffer entries touched.
     */
    [[nodiscard]] DirectedOfferChangeMap const&
    offers() const
    {
        return offers_;
    }

    /**
     * The DirectedOfferCounter entries touched.
     */
    [[nodiscard]] DirectedOfferChangeMap const&
    counters() const
    {
        return counters_;
    }

    /**
     * Whether no entry of either type was touched.
     */
    [[nodiscard]] bool
    empty() const
    {
        return offers_.empty() && counters_.empty();
    }
};

/**
 * @brief Invariants for DirectedOffer and DirectedOfferCounter ledger entries.
 *
 * Enforced when the DirectedOffer amendment is enabled:
 *  - Only DirectedOfferCreate creates a DirectedOffer and only
 *    DirectedOfferCounterCreate creates a DirectedOfferCounter; only
 *    DirectedOfferAccept and DirectedOfferCancel delete them; a failed
 *    transaction touches none.
 *  - An existing offer may only have its Amount reduced, in the same asset,
 *    by DirectedOfferAccept. A bid may only lose DestinationNode, and gain
 *    IssuerNode in its place when its destination issued the locked IOU, in
 *    DirectedOfferCancel. SponsorshipTransfer may change Sponsor only.
 *  - A stored Amount is positive, and for an MPT within the protocol maximum.
 *  - A new offer is well formed: tiers, counterparties or domain, and assets
 *    as DirectedOfferCreate's preflight requires. A new bid names an existing
 *    offer, its seller as Destination, a Quantity in the sold asset and an
 *    Amount in the payment asset.
 *
 * The threading fields PreviousTxnID and PreviousTxnLgrSeq change with every
 * modification and are not compared.
 */
class ValidDirectedOffer
{
private:
    DirectedOfferChanges changes_;

public:
    void
    visitEntry(bool, SLE::ConstRef, SLE::ConstRef);

    [[nodiscard]] bool
    finalize(STTx const&, TER const, XRPAmount const, ReadView const&, beast::Journal const&) const;
};

}  // namespace xrpl
