#include <xrpl/ledger/entries/DirectedOfferEntry.h>

#include <tests/libxrpl/ledger/EntryTestHelpers.h>

#include <xrpl/ledger/entries/DirectedOfferCounterEntry.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/SeqProxy.h>

#include <gtest/gtest.h>

namespace xrpl::test {

TEST(DirectedOfferEntryTests, constructors)
{
    EntryTestEnv e;

    SeqProxy const seq = SeqProxy::rawSequence(13);

    expectKeylet<DirectedOfferEntry>(
        e, keylet::directedOffer(e.alice.id(), seq), "directedOffer(id, seq)", e.alice.id(), seq);

    expectKeylet<DirectedOfferEntry>(
        e, keylet::directedOffer(e.someID()), "directedOffer(UInt256)", e.someID());
}

// An offer inserted through the entry is found again by both constructors,
// and by nothing that names another seller, sequence or entry type.
TEST(DirectedOfferEntryTests, resolves_inserted_entry)
{
    EntryTestEnv e;

    SeqProxy const seq = SeqProxy::rawSequence(13);
    Keylet const expected = keylet::directedOffer(e.alice.id(), seq);

    DirectedOfferEntryW offer(e.alice.id(), seq, e.apply());
    EXPECT_FALSE(offer.exists());
    offer.newSle();
    offer.insertIntoView();
    ASSERT_TRUE(offer.exists());
    EXPECT_EQ(offer->getType(), ltDIRECTED_OFFER);
    EXPECT_EQ(offer->key(), expected.key);

    DirectedOfferEntryW const bySeq(e.alice.id(), seq, e.apply());
    ASSERT_TRUE(bySeq.exists());
    EXPECT_EQ(bySeq.rawSle(), offer.rawSle());

    DirectedOfferEntryW const byID(expected.key, e.apply());
    ASSERT_TRUE(byID.exists());
    EXPECT_EQ(byID.rawSle(), offer.rawSle());

    // A read-only entry over the same view sees it too.
    DirectedOfferEntryR const readOnly(e.alice.id(), seq, e.apply());
    ASSERT_TRUE(readOnly.exists());
    EXPECT_EQ(readOnly.key(), expected.key);

    // The ledger the view was built over is untouched.
    EXPECT_FALSE(DirectedOfferEntryR(e.alice.id(), seq, e.read()).exists());

    EXPECT_FALSE(DirectedOfferEntryW(e.bob.id(), seq, e.apply()).exists());
    EXPECT_FALSE(DirectedOfferEntryW(e.alice.id(), SeqProxy::rawSequence(14), e.apply()).exists());
    // A bid of the same account and sequence is a different entry.
    EXPECT_FALSE(DirectedOfferCounterEntryW(e.alice.id(), seq, e.apply()).exists());
    // The offer's ID given where a bid's ID is expected names nothing, though
    // an entry with that key exists.
    EXPECT_FALSE(DirectedOfferCounterEntryW(expected.key, e.apply()).exists());
    EXPECT_FALSE(DirectedOfferCounterEntryR(expected.key, e.apply()).exists());

    // Erased through the entry's view, it is gone for every constructor.
    offer.eraseFromView();
    EXPECT_FALSE(offer.exists());
    EXPECT_FALSE(DirectedOfferEntryW(e.alice.id(), seq, e.apply()).exists());
    EXPECT_FALSE(DirectedOfferEntryW(expected.key, e.apply()).exists());
    EXPECT_FALSE(DirectedOfferEntryR(expected.key, e.apply()).exists());
}

TEST(DirectedOfferCounterEntryTests, constructors)
{
    EntryTestEnv e;

    SeqProxy const seq = SeqProxy::rawSequence(17);

    expectKeylet<DirectedOfferCounterEntry>(
        e,
        keylet::directedOfferCounter(e.bob.id(), seq),
        "directedOfferCounter(id, seq)",
        e.bob.id(),
        seq);

    expectKeylet<DirectedOfferCounterEntry>(
        e, keylet::directedOfferCounter(e.someID()), "directedOfferCounter(UInt256)", e.someID());
}

// A bid inserted through the entry is found again by both constructors, and
// by nothing that names another buyer, sequence or entry type.
TEST(DirectedOfferCounterEntryTests, resolves_inserted_entry)
{
    EntryTestEnv e;

    SeqProxy const seq = SeqProxy::rawSequence(17);
    Keylet const expected = keylet::directedOfferCounter(e.bob.id(), seq);

    DirectedOfferCounterEntryW counter(e.bob.id(), seq, e.apply());
    EXPECT_FALSE(counter.exists());
    counter.newSle();
    counter.insertIntoView();
    ASSERT_TRUE(counter.exists());
    EXPECT_EQ(counter->getType(), ltDIRECTED_OFFER_COUNTER);
    EXPECT_EQ(counter->key(), expected.key);

    DirectedOfferCounterEntryW const bySeq(e.bob.id(), seq, e.apply());
    ASSERT_TRUE(bySeq.exists());
    EXPECT_EQ(bySeq.rawSle(), counter.rawSle());

    DirectedOfferCounterEntryW const byID(expected.key, e.apply());
    ASSERT_TRUE(byID.exists());
    EXPECT_EQ(byID.rawSle(), counter.rawSle());

    // A read-only entry over the same view sees it too.
    DirectedOfferCounterEntryR const readOnly(e.bob.id(), seq, e.apply());
    ASSERT_TRUE(readOnly.exists());
    EXPECT_EQ(readOnly.key(), expected.key);

    // The ledger the view was built over is untouched.
    EXPECT_FALSE(DirectedOfferCounterEntryR(e.bob.id(), seq, e.read()).exists());

    EXPECT_FALSE(DirectedOfferCounterEntryW(e.alice.id(), seq, e.apply()).exists());
    EXPECT_FALSE(
        DirectedOfferCounterEntryW(e.bob.id(), SeqProxy::rawSequence(18), e.apply()).exists());
    // An offer of the same account and sequence is a different entry.
    EXPECT_FALSE(DirectedOfferEntryW(e.bob.id(), seq, e.apply()).exists());
    // The bid's ID given where an offer's ID is expected names nothing, though
    // an entry with that key exists.
    EXPECT_FALSE(DirectedOfferEntryW(expected.key, e.apply()).exists());
    EXPECT_FALSE(DirectedOfferEntryR(expected.key, e.apply()).exists());

    // Erased through the entry's view, it is gone for every constructor.
    counter.eraseFromView();
    EXPECT_FALSE(counter.exists());
    EXPECT_FALSE(DirectedOfferCounterEntryW(e.bob.id(), seq, e.apply()).exists());
    EXPECT_FALSE(DirectedOfferCounterEntryW(expected.key, e.apply()).exists());
    EXPECT_FALSE(DirectedOfferCounterEntryR(expected.key, e.apply()).exists());
}

// The two entry types have their own ledger types and keylet spaces, as
// docs/directed-offer.md lists them, so an offer and a bid never share a key.
TEST(DirectedOfferEntryTests, keylets_are_distinct_from_bids)
{
    EntryTestEnv const e;

    EXPECT_EQ(ltDIRECTED_OFFER, 0x00a0);
    EXPECT_EQ(ltDIRECTED_OFFER_COUNTER, 0x00a1);

    SeqProxy const seq = SeqProxy::rawSequence(21);
    Keylet const offer = keylet::directedOffer(e.alice.id(), seq);
    Keylet const counter = keylet::directedOfferCounter(e.alice.id(), seq);

    EXPECT_EQ(offer.type, ltDIRECTED_OFFER);
    EXPECT_EQ(counter.type, ltDIRECTED_OFFER_COUNTER);
    EXPECT_NE(offer.key, counter.key);

    // Neither collides with the entries built from the same account and
    // sequence that already exist.
    EXPECT_NE(offer.key, keylet::offer(e.alice.id(), seq).key);
    EXPECT_NE(offer.key, keylet::escrow(e.alice.id(), seq).key);
    EXPECT_NE(offer.key, keylet::check(e.alice.id(), seq).key);
    EXPECT_NE(counter.key, keylet::offer(e.alice.id(), seq).key);
    EXPECT_NE(counter.key, keylet::escrow(e.alice.id(), seq).key);
    EXPECT_NE(counter.key, keylet::check(e.alice.id(), seq).key);

    // The account and the sequence both go into the key.
    EXPECT_NE(offer.key, keylet::directedOffer(e.bob.id(), seq).key);
    EXPECT_NE(offer.key, keylet::directedOffer(e.alice.id(), SeqProxy::rawSequence(22)).key);
    EXPECT_NE(counter.key, keylet::directedOfferCounter(e.bob.id(), seq).key);
    EXPECT_NE(
        counter.key, keylet::directedOfferCounter(e.alice.id(), SeqProxy::rawSequence(22)).key);

    // A ticket and a sequence of the same number make the same entry, as for
    // an Escrow.
    EXPECT_EQ(offer.key, keylet::directedOffer(e.alice.id(), SeqProxy::rawTicket(21)).key);
    EXPECT_EQ(counter.key, keylet::directedOfferCounter(e.alice.id(), SeqProxy::rawTicket(21)).key);
}

}  // namespace xrpl::test
