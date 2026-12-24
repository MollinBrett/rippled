#include <xrpl/ledger/helpers/DirectedOfferHelpers.h>

#include <tests/libxrpl/helpers/TxTest.h>

#include <xrpl/basics/Number.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/hash/uhash.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/ApplyViewImpl.h>
#include <xrpl/ledger/ReadView.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Asset.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/LedgerFormats.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/Rules.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STArray.h>
#include <xrpl/protocol/STLedgerEntry.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/SeqProxy.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/UintTypes.h>

#include <boost/multiprecision/cpp_int.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace xrpl::test {

namespace {

using boost::multiprecision::cpp_int;
using boost::multiprecision::cpp_rational;

// The limits the cases below are written against, spelled out so a change to
// either constant is noticed here.
static_assert(STAmount::kMaxNativeN == 100'000'000'000'000'000ull);
static_assert(kMaxMpTokenAmount == 9'223'372'036'854'775'807ull);
static_assert(STAmount::kMinValue == 1'000'000'000'000'000ull);
static_assert(STAmount::kMaxValue == 9'999'999'999'999'999ull);
static_assert(STAmount::kMinOffset == -96);
static_assert(STAmount::kMaxOffset == 80);

//------------------------------------------------------------------------------
// Assets and amounts

Issue
usd()
{
    return Issue{toCurrency("USD"), AccountID{1}};
}

Issue
eur()
{
    return Issue{toCurrency("EUR"), AccountID{2}};
}

MPTIssue
mptA()
{
    return MPTIssue{makeMptID(1, AccountID{3})};
}

MPTIssue
mptB()
{
    return MPTIssue{makeMptID(2, AccountID{3})};
}

// mantissa x 10^exponent USD.
STAmount
iou(std::uint64_t mantissa, int exponent = 0)
{
    return STAmount{usd(), mantissa, exponent};
}

// mantissa x 10^exponent EUR.
STAmount
iouEur(std::uint64_t mantissa, int exponent = 0)
{
    return STAmount{eur(), mantissa, exponent};
}

STAmount
drops(std::uint64_t count)
{
    return STAmount{xrpIssue(), count};
}

// Whole units of the first MPT.
STAmount
units(std::uint64_t count)
{
    return STAmount{mptA(), count};
}

// Whole units of the second MPT.
STAmount
unitsB(std::uint64_t count)
{
    return STAmount{mptB(), count};
}

STAmount
negativeAmount(Asset const& asset, std::uint64_t mantissa)
{
    return STAmount{asset, mantissa, 0, true};
}

//------------------------------------------------------------------------------
// Hand-written expectations

testing::AssertionResult
productIs(
    STAmount const& quantity,
    STAmount const& unitPrice,
    Asset const& paymentAsset,
    STAmount const& expected)
{
    auto const actual = directedOfferProduct(quantity, unitPrice, paymentAsset);
    std::string const what = quantity.getFullText() + " x " + unitPrice.getFullText();
    if (!actual)
    {
        return testing::AssertionFailure()
            << what << ": expected " << expected.getFullText() << ", got no price";
    }
    if (actual->asset() != paymentAsset)
    {
        return testing::AssertionFailure()
            << what << ": " << actual->getFullText() << " is not in the payment asset";
    }
    if (*actual != expected)
    {
        return testing::AssertionFailure()
            << what << ": expected " << expected.getFullText() << ", got " << actual->getFullText();
    }
    return testing::AssertionSuccess();
}

testing::AssertionResult
noProduct(STAmount const& quantity, STAmount const& unitPrice, Asset const& paymentAsset)
{
    auto const actual = directedOfferProduct(quantity, unitPrice, paymentAsset);
    if (actual)
    {
        return testing::AssertionFailure()
            << quantity.getFullText() << " x " << unitPrice.getFullText()
            << ": expected no price, got " << actual->getFullText();
    }
    return testing::AssertionSuccess();
}

//------------------------------------------------------------------------------
// Independent computation, in arbitrary-precision arithmetic

cpp_int
powerOfTen(int exponent)
{
    cpp_int result{1};
    for (int i = 0; i < exponent; ++i)
        result *= 10;
    return result;
}

// The exact value mantissa x 10^exponent.
cpp_rational
decimal(std::uint64_t mantissa, int exponent)
{
    if (exponent >= 0)
    {
        cpp_int const whole = cpp_int{mantissa} * powerOfTen(exponent);
        return cpp_rational{whole};
    }
    return cpp_rational{cpp_int{mantissa}, powerOfTen(-exponent)};
}

// The exact value of a positive amount.
cpp_rational
exactValue(STAmount const& amount)
{
    return decimal(amount.mantissa(), amount.exponent());
}

// The smallest whole number not below a positive value.
cpp_int
ceiling(cpp_rational const& value)
{
    cpp_int const num = numerator(value);
    cpp_int const den = denominator(value);
    cpp_int whole = num / den;
    if (num % den != 0)
        ++whole;
    return whole;
}

// The smallest whole number of drops or MPT units not below exact, if the
// asset can hold that many.
std::optional<STAmount>
integralCeiling(cpp_rational const& exact, Asset const& asset)
{
    cpp_int const max{isXRP(asset) ? STAmount::kMaxNativeN : kMaxMpTokenAmount};
    cpp_int const whole = ceiling(exact);
    if (whole > max)
        return std::nullopt;
    return STAmount{asset, whole.convert_to<std::uint64_t>()};
}

// The smallest 16-digit IOU amount not below exact: the smallest IOU amount
// for a value below it, and none for a value above the largest.
std::optional<STAmount>
iouCeiling(cpp_rational const& exact, Asset const& asset)
{
    cpp_rational const low{cpp_int{STAmount::kMinValue}};
    cpp_rational const high = low * 10;

    // Move the decimal point until 16 digits are left of it.
    cpp_rational scaled = exact;
    int exponent = 0;
    for (; scaled >= high; ++exponent)
        scaled /= 10;
    for (; scaled < low; --exponent)
        scaled *= 10;

    cpp_int mantissa = ceiling(scaled);
    if (mantissa > STAmount::kMaxValue)
    {
        mantissa /= 10;
        ++exponent;
    }
    if (exponent > STAmount::kMaxOffset)
        return std::nullopt;
    if (exponent < STAmount::kMinOffset)
        return STAmount{asset, STAmount::kMinValue, STAmount::kMinOffset};
    return STAmount{asset, mantissa.convert_to<std::uint64_t>(), exponent};
}

// The value of the amount an asset can represent just below a positive one;
// below the smallest IOU amount there is only zero.
cpp_rational
justBelow(STAmount const& amount)
{
    if (!amount.integral() && amount.mantissa() == STAmount::kMinValue &&
        amount.exponent() == STAmount::kMinOffset)
        return cpp_rational{0};
    if (amount.integral() || amount.mantissa() > STAmount::kMinValue)
        return decimal(amount.mantissa() - 1, amount.exponent());
    return decimal(STAmount::kMaxValue, amount.exponent() - 1);
}

// Whether an IOU can hold a value that is not negative without rounding it:
// zero, or at most sixteen significant digits with an exponent in range.
bool
iouHoldsExactly(cpp_rational const& exact)
{
    if (exact == 0)
        return true;

    cpp_rational const low{cpp_int{STAmount::kMinValue}};
    cpp_rational const high = low * 10;

    cpp_rational scaled = exact;
    int exponent = 0;
    for (; scaled >= high; ++exponent)
        scaled /= 10;
    for (; scaled < low; --exponent)
        scaled *= 10;

    return denominator(scaled) == 1 && exponent >= STAmount::kMinOffset &&
        exponent <= STAmount::kMaxOffset;
}

// One operand of a product: the amount given to directedOfferProduct, and the
// same value computed from the digits the test wrote.
struct Operand
{
    STAmount amount;
    cpp_rational exact;
};

Operand
iouOperand(Issue const& issue, std::uint64_t mantissa, int exponent)
{
    return {.amount = STAmount{issue, mantissa, exponent}, .exact = decimal(mantissa, exponent)};
}

Operand
integralOperand(Asset const& asset, std::uint64_t count)
{
    return {.amount = STAmount{asset, count}, .exact = decimal(count, 0)};
}

// How the cases of a table came out, to show the table reaches every branch.
struct Tally
{
    int exact = 0;
    int roundedUp = 0;
    int unrepresentable = 0;
};

testing::AssertionResult
matchesOracle(
    Operand const& quantity,
    Operand const& unitPrice,
    Asset const& paymentAsset,
    Tally& tally)
{
    std::string const what = quantity.amount.getFullText() + " x " + unitPrice.amount.getFullText();

    if (exactValue(quantity.amount) != quantity.exact ||
        exactValue(unitPrice.amount) != unitPrice.exact)
    {
        return testing::AssertionFailure()
            << what << ": an operand is not the value the test wrote";
    }

    cpp_rational const exact = quantity.exact * unitPrice.exact;
    auto const expected = paymentAsset.integral() ? integralCeiling(exact, paymentAsset)
                                                  : iouCeiling(exact, paymentAsset);
    auto const actual = directedOfferProduct(quantity.amount, unitPrice.amount, paymentAsset);

    if (!expected)
    {
        if (actual)
        {
            return testing::AssertionFailure()
                << what << ": expected no price, got " << actual->getFullText();
        }
        ++tally.unrepresentable;
        return testing::AssertionSuccess();
    }

    if (!actual)
    {
        return testing::AssertionFailure()
            << what << ": expected " << expected->getFullText() << ", got no price";
    }
    if (actual->asset() != paymentAsset || *actual != *expected)
    {
        return testing::AssertionFailure() << what << ": expected " << expected->getFullText()
                                           << ", got " << actual->getFullText();
    }

    // However the expectation was built, the price is right only if it is not
    // below the exact product and nothing the asset can represent lies between.
    cpp_rational const paid = exactValue(*actual);
    if (paid < exact)
    {
        return testing::AssertionFailure()
            << what << ": " << actual->getFullText() << " is below the exact product";
    }
    if (justBelow(*actual) >= exact)
    {
        return testing::AssertionFailure() << what << ": " << actual->getFullText()
                                           << " is not the smallest amount that covers it";
    }

    // A product does not depend on the order of its operands.
    auto const swapped = directedOfferProduct(unitPrice.amount, quantity.amount, paymentAsset);
    if (!swapped || *swapped != *actual)
    {
        return testing::AssertionFailure()
            << what << ": the operands in the other order give a different price";
    }

    ++(paid == exact ? tally.exact : tally.roundedUp);
    return testing::AssertionSuccess();
}

// Sixteen-digit and short mantissas for IOU quantities: thirds, repeating
// digits and the two ends of the mantissa range.
constexpr std::array<std::uint64_t, 9> kIouMantissas{
    1,
    3,
    7,
    15,
    1'000'000'000'000'001,
    1'234'567'890'123'456,
    3'333'333'333'333'333,
    6'666'666'666'666'667,
    9'999'999'999'999'999,
};

// Exponents that put those mantissas from far below one unit to far above.
constexpr std::array<int, 8> kIouExponents{-18, -16, -15, -3, -1, 0, 1, 2};

// Whole numbers of drops or MPT units, up to the XRP maximum.
constexpr std::array<std::uint64_t, 10> kIntegralCounts{
    1,
    2,
    3,
    7,
    10,
    999,
    1'000'000,
    123'456'789'012,
    99'999'999'999'999'999,
    100'000'000'000'000'000,
};

//------------------------------------------------------------------------------
// Price tiers and ledger entries built by hand

struct Tier
{
    STAmount minQuantity;
    STAmount unitPrice;
};

STArray
makeTiers(std::initializer_list<Tier> tiers)
{
    STArray array{sfPriceTiers};
    for (auto const& tier : tiers)
    {
        array.push_back(STObject::makeInnerObject(sfPriceTier));
        STObject& entry = array.back();
        entry[sfMinQuantity] = tier.minQuantity;
        entry[sfUnitPrice] = tier.unitPrice;
    }
    return array;
}

testing::AssertionResult
priceIs(
    STArray const& tiers,
    STAmount const& quantity,
    Asset const& paymentAsset,
    STAmount const& expected)
{
    auto const price = directedOfferPrice(tiers, quantity, paymentAsset);
    if (!price)
    {
        return testing::AssertionFailure()
            << quantity.getFullText() << ": expected " << expected.getFullText() << ", got "
            << transToken(price.error());
    }
    if (price->asset() != paymentAsset || *price != expected)
    {
        return testing::AssertionFailure()
            << quantity.getFullText() << ": expected " << expected.getFullText() << ", got "
            << price->getFullText();
    }
    return testing::AssertionSuccess();
}

testing::AssertionResult
priceFails(
    STArray const& tiers,
    STAmount const& quantity,
    Asset const& paymentAsset,
    TER const expected)
{
    auto const price = directedOfferPrice(tiers, quantity, paymentAsset);
    if (price)
    {
        return testing::AssertionFailure()
            << quantity.getFullText() << ": expected " << transToken(expected) << ", got "
            << price->getFullText();
    }
    if (price.error() != expected)
    {
        return testing::AssertionFailure()
            << quantity.getFullText() << ": expected " << transToken(expected) << ", got "
            << transToken(price.error());
    }
    return testing::AssertionSuccess();
}

AccountID const&
seller()
{
    static AccountID const kSeller{9};
    return kSeller;
}

// A DirectedOffer with amount still locked. Only the fields the helpers under
// test read are set.
SLE
makeOffer(STAmount const& amount)
{
    SLE offer{keylet::directedOffer(seller(), SeqProxy::rawSequence(1))};
    offer[sfAccount] = seller();
    offer[sfAmount] = amount;
    return offer;
}

beast::Journal
nullJournal()
{
    return beast::Journal{beast::Journal::getNullSink()};
}

// Every quantity must have a price, and none may cost less than the one
// before it. The quantities are given in increasing order.
void
expectNeverCheaper(
    std::vector<STAmount> const& quantities,
    STAmount const& unitPrice,
    Asset const& paymentAsset)
{
    std::optional<STAmount> first;
    std::optional<STAmount> previous;
    for (std::size_t i = 0; i < quantities.size(); ++i)
    {
        STAmount const& quantity = quantities[i];
        if (i > 0)
        {
            ASSERT_LT(quantities[i - 1], quantity) << "the quantities are not increasing";
        }

        auto const price = directedOfferProduct(quantity, unitPrice, paymentAsset);
        if (!price)
        {
            FAIL() << quantity.getFullText() << " x " << unitPrice.getFullText() << " has no price";
        }
        if (previous)
        {
            ASSERT_LE(*previous, *price)
                << quantity.getFullText() << " costs less than a smaller quantity";
        }
        else
        {
            first = price;
        }
        previous = price;
    }

    // The quantities span more than one price, so the comparison is not of a
    // constant with itself.
    if (!first || !previous)
    {
        FAIL() << "no quantities to compare";
    }
    EXPECT_LT(*first, *previous);
}

}  // namespace

//------------------------------------------------------------------------------
// directedOfferProduct

// An exact product comes back unchanged, in the payment asset, for every
// pairing of sold and payment asset.
TEST(DirectedOfferHelpersGtest, product_is_exact_for_every_asset_pair)
{
    // IOU sold for XRP: 25 USD at 4 drops each.
    EXPECT_TRUE(productIs(iou(25), drops(4), xrpIssue(), drops(100)));
    // IOU sold for an MPT: 2.5 USD at 4 units each.
    EXPECT_TRUE(productIs(iou(25, -1), units(4), mptA(), units(10)));
    // MPT sold for an IOU: 7 units at 1.25 USD each.
    EXPECT_TRUE(productIs(units(7), iou(125, -2), usd(), iou(875, -2)));
    // XRP sold for an IOU: 2 XRP at 0.0000015 USD a drop.
    EXPECT_TRUE(productIs(drops(2'000'000), iou(15, -7), usd(), iou(3)));
    // IOU sold for an IOU: 12.5 USD at 0.8 EUR each.
    EXPECT_TRUE(productIs(iou(125, -1), iouEur(8, -1), eur(), iouEur(10)));

    // Two integral assets always multiply exactly.
    EXPECT_TRUE(productIs(units(1'000), drops(250), xrpIssue(), drops(250'000)));
    EXPECT_TRUE(productIs(drops(1'000'000), units(3), mptA(), units(3'000'000)));
    EXPECT_TRUE(productIs(unitsB(12), units(12), mptA(), units(144)));

    // Sixteen significant digits on both sides, still exact.
    EXPECT_TRUE(
        productIs(iou(1'234'567'890'123'456, -15), drops(1'000'000), xrpIssue(), drops(1'234'568)));
    EXPECT_TRUE(productIs(
        iou(1'234'567'890'123'456, -6),
        drops(1'000'000),
        xrpIssue(),
        drops(1'234'567'890'123'456)));
    EXPECT_TRUE(productIs(
        iou(3), iouEur(3'333'333'333'333'333, -16), eur(), iouEur(9'999'999'999'999'999, -16)));
}

// A fraction of a drop is charged as a whole drop, whatever its size.
TEST(DirectedOfferHelpersGtest, product_rounds_up_to_whole_drops)
{
    Asset const xrp = xrpIssue();

    // 0.5 x 3 = 1.5
    EXPECT_TRUE(productIs(iou(5, -1), drops(3), xrp, drops(2)));
    // 2.5 x 3 = 7.5
    EXPECT_TRUE(productIs(iou(25, -1), drops(3), xrp, drops(8)));
    // 0.1 x 3 = 0.3: less than half a drop still costs one.
    EXPECT_TRUE(productIs(iou(1, -1), drops(3), xrp, drops(1)));
    // 0.3333333333333333 x 3 = 0.9999999999999999
    EXPECT_TRUE(productIs(iou(3'333'333'333'333'333, -16), drops(3), xrp, drops(1)));
    // 0.3333333333333334 x 3 = 1.0000000000000002: the smallest excess over
    // a whole drop costs the next one.
    EXPECT_TRUE(productIs(iou(3'333'333'333'333'334, -16), drops(3), xrp, drops(2)));
    // 1.000000000000001 x 1
    EXPECT_TRUE(productIs(iou(1'000'000'000'000'001, -15), drops(1), xrp, drops(2)));
    // 1.000000000000001 x 1'000'000 = 1'000'000.000000001
    EXPECT_TRUE(
        productIs(iou(1'000'000'000'000'001, -15), drops(1'000'000), xrp, drops(1'000'001)));

    // An exact product is not rounded.
    EXPECT_TRUE(productIs(iou(5, -1), drops(4), xrp, drops(2)));
    EXPECT_TRUE(productIs(iou(1, -1), drops(10), xrp, drops(1)));
}

// A fraction of an MPT unit is charged as a whole unit.
TEST(DirectedOfferHelpersGtest, product_rounds_up_to_whole_mpt_units)
{
    Asset const mpt = mptA();

    // 0.5 x 7 = 3.5
    EXPECT_TRUE(productIs(iou(5, -1), units(7), mpt, units(4)));
    // 1.5 x 7 = 10.5
    EXPECT_TRUE(productIs(iou(15, -1), units(7), mpt, units(11)));
    // 0.01 x 7 = 0.07
    EXPECT_TRUE(productIs(iou(1, -2), units(7), mpt, units(1)));
    // 1.000000000000001 x 1
    EXPECT_TRUE(productIs(iou(1'000'000'000'000'001, -15), units(1), mpt, units(2)));
    // 0.9999999999999999 x (2^63 - 1) = 9223372036854774884.66...
    EXPECT_TRUE(productIs(
        iou(9'999'999'999'999'999, -16),
        units(kMaxMpTokenAmount),
        mpt,
        units(9'223'372'036'854'774'885)));

    // An exact product is not rounded.
    EXPECT_TRUE(productIs(iou(5, -1), units(8), mpt, units(4)));
}

// A positive quantity at a positive price never costs nothing, however small
// the product.
TEST(DirectedOfferHelpersGtest, product_never_rounds_to_zero)
{
    // Every power of ten from the smallest IOU, 10^-81, up to one tenth.
    for (int exponent = STAmount::kMinOffset; exponent <= -16; ++exponent)
    {
        SCOPED_TRACE(exponent);
        STAmount const quantity = iou(STAmount::kMinValue, exponent);
        EXPECT_TRUE(productIs(quantity, drops(1), xrpIssue(), drops(1)));
        EXPECT_TRUE(productIs(quantity, units(1), mptA(), units(1)));
    }

    // The smallest IOU at the highest prices: 10^-64 of a drop, and less than
    // 10^-62 of an MPT unit.
    STAmount const smallest = iou(STAmount::kMinValue, STAmount::kMinOffset);
    EXPECT_TRUE(productIs(smallest, drops(STAmount::kMaxNativeN), xrpIssue(), drops(1)));
    EXPECT_TRUE(productIs(smallest, units(kMaxMpTokenAmount), mptA(), units(1)));

    // In an IOU the smallest product is the smallest IOU, not zero.
    EXPECT_TRUE(productIs(
        drops(1),
        iouEur(STAmount::kMinValue, STAmount::kMinOffset),
        eur(),
        iouEur(STAmount::kMinValue, STAmount::kMinOffset)));
}

// The price in drops or MPT units is the mathematical ceiling of the exact
// product, checked against arbitrary-precision arithmetic over a table of
// IOU quantities and whole-number prices.
TEST(DirectedOfferHelpersGtest, product_in_drops_or_mpt_units_is_the_exact_ceiling)
{
    constexpr std::array<std::uint64_t, 8> kPrices{1, 2, 3, 7, 10, 999, 1'000'000, 123'456'789};

    for (Asset const& paymentAsset : {Asset{xrpIssue()}, Asset{mptA()}})
    {
        SCOPED_TRACE(to_string(paymentAsset));
        std::uint64_t const max = isXRP(paymentAsset) ? STAmount::kMaxNativeN : kMaxMpTokenAmount;

        Tally tally;
        for (auto const mantissa : kIouMantissas)
        {
            for (auto const exponent : kIouExponents)
            {
                auto const quantity = iouOperand(usd(), mantissa, exponent);
                for (auto const price : kPrices)
                {
                    ASSERT_TRUE(matchesOracle(
                        quantity, integralOperand(paymentAsset, price), paymentAsset, tally));
                }
                // The highest price the asset allows.
                ASSERT_TRUE(matchesOracle(
                    quantity, integralOperand(paymentAsset, max), paymentAsset, tally));
            }
        }

        // 9 mantissas x 8 exponents x 9 prices, with each outcome well
        // represented.
        EXPECT_EQ(tally.exact + tally.roundedUp + tally.unrepresentable, 648);
        EXPECT_GT(tally.exact, 100);
        EXPECT_GT(tally.roundedUp, 100);
        EXPECT_GT(tally.unrepresentable, 50);
    }
}

// Two whole numbers multiply to a whole number: the price in drops or MPT
// units is the product itself, or nothing when it is above the maximum.
TEST(DirectedOfferHelpersGtest, product_of_two_integral_amounts_is_never_rounded)
{
    struct Pair
    {
        Asset sold;
        Asset payment;
    };
    std::vector<Pair> const pairs{
        {.sold = mptB(), .payment = xrpIssue()},
        {.sold = xrpIssue(), .payment = mptA()},
        {.sold = mptB(), .payment = mptA()},
    };

    for (auto const& pair : pairs)
    {
        SCOPED_TRACE(to_string(pair.sold) + " for " + to_string(pair.payment));
        Tally tally;
        for (auto const count : kIntegralCounts)
        {
            for (auto const price : kIntegralCounts)
            {
                ASSERT_TRUE(matchesOracle(
                    integralOperand(pair.sold, count),
                    integralOperand(pair.payment, price),
                    pair.payment,
                    tally));
            }
        }

        EXPECT_EQ(tally.roundedUp, 0);
        EXPECT_GT(tally.exact, 30);
        EXPECT_GT(tally.unrepresentable, 10);
    }
}

// The price in an IOU is the smallest 16-digit amount not below the exact
// product, checked against arbitrary-precision arithmetic for IOU, XRP and
// MPT quantities.
TEST(DirectedOfferHelpersGtest, product_in_an_iou_is_the_smallest_amount_not_below)
{
    constexpr std::array<std::uint64_t, 6> kPriceMantissas{
        1,
        3,
        7,
        1'000'000'000'000'001,
        3'333'333'333'333'333,
        9'999'999'999'999'999,
    };
    constexpr std::array<int, 6> kPriceExponents{-20, -16, -15, -1, 0, 3};

    Asset const paymentAsset = eur();

    // Every quantity against every price.
    auto const run = [&](std::vector<Operand> const& quantities, Tally& tally) {
        for (auto const& quantity : quantities)
        {
            for (auto const mantissa : kPriceMantissas)
            {
                for (auto const exponent : kPriceExponents)
                {
                    ASSERT_TRUE(matchesOracle(
                        quantity, iouOperand(eur(), mantissa, exponent), paymentAsset, tally));
                }
            }
        }
    };

    {
        SCOPED_TRACE("IOU sold for an IOU");
        std::vector<Operand> quantities;
        for (auto const mantissa : kIouMantissas)
        {
            for (auto const exponent : kIouExponents)
                quantities.push_back(iouOperand(usd(), mantissa, exponent));
        }

        Tally tally;
        run(quantities, tally);
        if (testing::Test::HasFatalFailure())
            return;

        // 72 quantities x 36 prices, none outside the range of an IOU.
        EXPECT_EQ(tally.exact + tally.roundedUp, 2592);
        EXPECT_EQ(tally.unrepresentable, 0);
        EXPECT_GT(tally.exact, 500);
        EXPECT_GT(tally.roundedUp, 500);
    }

    {
        SCOPED_TRACE("XRP sold for an IOU");
        std::vector<Operand> quantities;
        for (auto const count : kIntegralCounts)
            quantities.push_back(integralOperand(xrpIssue(), count));

        Tally tally;
        run(quantities, tally);
        if (testing::Test::HasFatalFailure())
            return;

        EXPECT_EQ(tally.exact + tally.roundedUp, 360);
        EXPECT_EQ(tally.unrepresentable, 0);
        EXPECT_GT(tally.exact, 100);
        EXPECT_GT(tally.roundedUp, 50);
    }

    {
        SCOPED_TRACE("MPT sold for an IOU");
        std::vector<Operand> quantities;
        for (auto const count : kIntegralCounts)
            quantities.push_back(integralOperand(mptA(), count));
        // Nineteen digits: three more than an IOU keeps.
        quantities.push_back(integralOperand(mptA(), kMaxMpTokenAmount));

        Tally tally;
        run(quantities, tally);
        if (testing::Test::HasFatalFailure())
            return;

        EXPECT_EQ(tally.exact + tally.roundedUp, 396);
        EXPECT_EQ(tally.unrepresentable, 0);
        EXPECT_GT(tally.exact, 100);
        EXPECT_GT(tally.roundedUp, 50);
    }
}

// Rounding sixteen nines up gives a seventeenth digit, which becomes a one
// with the exponent raised.
TEST(DirectedOfferHelpersGtest, product_rounding_carries_into_the_next_exponent)
{
    // 9999999999999990 x 1.000000000000001 = 9999999999999999.99999999999999
    EXPECT_TRUE(productIs(
        iou(9'999'999'999'999'990),
        iouEur(1'000'000'000'000'001, -15),
        eur(),
        iouEur(1'000'000'000'000'000, 1)));

    // The same digits from an MPT quantity.
    EXPECT_TRUE(productIs(
        units(9'999'999'999'999'990),
        iouEur(1'000'000'000'000'001, -15),
        eur(),
        iouEur(1'000'000'000'000'000, 1)));

    // 9999999999999999 x 0.9999999999999999 = 9999999999999998.0000000000000001
    // rounds up in the last digit only.
    EXPECT_TRUE(productIs(
        iou(9'999'999'999'999'999),
        iouEur(9'999'999'999'999'999, -16),
        eur(),
        iouEur(9'999'999'999'999'999)));

    // The carry at the highest exponent but one still fits: 10^95.
    EXPECT_TRUE(productIs(
        iou(9'999'999'999'999'990, 79),
        iouEur(1'000'000'000'000'001, -15),
        eur(),
        iouEur(STAmount::kMinValue, STAmount::kMaxOffset)));

    // At the highest exponent the carry leaves the range of an IOU.
    EXPECT_TRUE(noProduct(
        iou(9'999'999'999'999'990, STAmount::kMaxOffset),
        iouEur(1'000'000'000'000'001, -15),
        eur()));
}

// A price of exactly 10^17 drops is allowed; anything above, by a whole drop
// or by a fraction that rounds up, is not.
TEST(DirectedOfferHelpersGtest, product_at_and_above_the_xrp_maximum)
{
    Asset const xrp = xrpIssue();
    STAmount const max = drops(STAmount::kMaxNativeN);

    // Exactly the maximum.
    EXPECT_TRUE(productIs(iou(1, 17), drops(1), xrp, max));
    EXPECT_TRUE(productIs(iou(1, 9), drops(100'000'000), xrp, max));
    EXPECT_TRUE(productIs(iou(1), max, xrp, max));
    EXPECT_TRUE(productIs(units(STAmount::kMaxNativeN), drops(1), xrp, max));

    // 100100100100100.1 x 999 = 99999999999999999.9 rounds up to the maximum.
    EXPECT_TRUE(productIs(iou(1'001'001'001'001'001, -1), drops(999), xrp, max));

    // One drop above.
    EXPECT_TRUE(noProduct(units(STAmount::kMaxNativeN + 1), drops(1), xrp));
    // 990099009900990.1 x 101 = 100000000000000000.1 rounds up past it.
    EXPECT_TRUE(noProduct(iou(9'900'990'099'009'901, -1), drops(101), xrp));
    // 100100100100100.2 x 999 = 100000000000000099.8
    EXPECT_TRUE(noProduct(iou(1'001'001'001'001'002, -1), drops(999), xrp));
    // The next IOU above 10^17.
    EXPECT_TRUE(noProduct(iou(1'000'000'000'000'001, 2), drops(1), xrp));
    // Ten times the maximum, and far beyond it.
    EXPECT_TRUE(noProduct(iou(1, 10), drops(100'000'000), xrp));
    EXPECT_TRUE(noProduct(iou(10), max, xrp));
    EXPECT_TRUE(noProduct(iou(1, 30), max, xrp));
    EXPECT_TRUE(noProduct(iou(9'999'999'999'999'999, STAmount::kMaxOffset), max, xrp));

    // The limit is the payment asset's: 10^18 fits in an MPT, not in XRP.
    EXPECT_TRUE(noProduct(iou(1, 18), drops(1), xrp));
    EXPECT_TRUE(productIs(iou(1, 18), units(1), mptA(), units(1'000'000'000'000'000'000)));
}

// A price of exactly 2^63 - 1 MPT units is allowed; anything above, by a
// whole unit or by a fraction that rounds up, is not.
TEST(DirectedOfferHelpersGtest, product_at_and_above_the_mpt_maximum)
{
    Asset const mpt = mptA();
    STAmount const max = units(kMaxMpTokenAmount);

    // Exactly the maximum: 2^63 - 1 = 7 x 1317624576693539401.
    EXPECT_TRUE(productIs(drops(1), max, mpt, max));
    EXPECT_TRUE(productIs(iou(1), max, mpt, max));
    EXPECT_TRUE(productIs(unitsB(kMaxMpTokenAmount), units(1), mpt, max));
    EXPECT_TRUE(productIs(unitsB(1'317'624'576'693'539'401), units(7), mpt, max));

    // 401697314439910.1 x 22961 = 9223372036854775806.1 rounds up to the
    // maximum.
    EXPECT_TRUE(productIs(iou(4'016'973'144'399'101, -1), units(22'961), mpt, max));

    // One unit above: 2^62 x 2 = 2^63.
    EXPECT_TRUE(noProduct(unitsB(4'611'686'018'427'387'904), units(2), mpt));
    // 719283477879963.8 x 12823 = 9223372036854775807.4 rounds up past it.
    EXPECT_TRUE(noProduct(iou(7'192'834'778'799'638, -1), units(12'823), mpt));
    // The next IOU above one, at the highest price.
    EXPECT_TRUE(noProduct(iou(1'000'000'000'000'001, -15), max, mpt));
    // An MPT sold for an MPT with a product of 2 x 10^19.
    EXPECT_TRUE(noProduct(unitsB(4'000'000'000), units(5'000'000'000), mpt));
    // Far beyond it.
    EXPECT_TRUE(noProduct(unitsB(kMaxMpTokenAmount), max, mpt));
    EXPECT_TRUE(noProduct(iou(9'999'999'999'999'999, STAmount::kMaxOffset), max, mpt));
}

// A product above the largest IOU has no price.
TEST(DirectedOfferHelpersGtest, product_above_the_largest_iou_has_no_price)
{
    Asset const payment = eur();
    STAmount const largest = iouEur(STAmount::kMaxValue, STAmount::kMaxOffset);

    // 10^55 x 10^40 = 10^95, the highest power of ten an IOU holds.
    EXPECT_TRUE(productIs(
        iou(1, 55), iouEur(1, 40), payment, iouEur(STAmount::kMinValue, STAmount::kMaxOffset)));
    // 10^56 x 10^40 = 10^96
    EXPECT_TRUE(noProduct(iou(1, 56), iouEur(1, 40), payment));

    // The largest IOU exactly, and the next product above it.
    EXPECT_TRUE(
        productIs(iou(STAmount::kMaxValue, STAmount::kMaxOffset), iouEur(1), payment, largest));
    EXPECT_TRUE(noProduct(
        iou(STAmount::kMaxValue, STAmount::kMaxOffset),
        iouEur(1'000'000'000'000'001, -15),
        payment));
    EXPECT_TRUE(noProduct(iou(STAmount::kMaxValue, STAmount::kMaxOffset), largest, payment));

    // Integral quantities reach the top too.
    // 10^17 x 9999999999999999e63
    EXPECT_TRUE(
        productIs(drops(STAmount::kMaxNativeN), iouEur(STAmount::kMaxValue, 63), payment, largest));
    // 10^17 x 10^79 = 10^96
    EXPECT_TRUE(noProduct(drops(STAmount::kMaxNativeN), iouEur(1, 79), payment));
    // (2^63 - 1) x 10^77 = 9.223372036854775807 x 10^95, rounded up in the
    // sixteenth digit.
    EXPECT_TRUE(productIs(
        units(kMaxMpTokenAmount),
        iouEur(1, 77),
        payment,
        iouEur(9'223'372'036'854'776, STAmount::kMaxOffset)));
    // (2^63 - 1) x 10^78
    EXPECT_TRUE(noProduct(units(kMaxMpTokenAmount), iouEur(1, 78), payment));
}

// The function does not require the price to be in the payment asset. Two
// whole-number operands priced into an IOU have a short mantissa product,
// which is scaled up to the 16 digits an IOU carries.
TEST(DirectedOfferHelpersGtest, whole_number_operands_into_an_iou_are_scaled_up)
{
    Asset const payment = eur();

    // 3 drops x 7 units = 21 EUR.
    EXPECT_TRUE(productIs(drops(3), units(7), payment, iouEur(21)));
    // 1 x 1 = 1 EUR.
    EXPECT_TRUE(productIs(units(1), unitsB(1), payment, iouEur(1)));
    // 123,456 x 1,000 = 123,456,000 EUR.
    EXPECT_TRUE(productIs(drops(123'456), units(1'000), payment, iouEur(123'456'000)));
}

// A product below the smallest IOU amount, 10^-81, rounds up to it: like every
// other product it is rounded in the seller's favour, never to nothing and
// never refused.
TEST(DirectedOfferHelpersGtest, product_below_the_smallest_iou_rounds_up_to_it)
{
    Asset const payment = eur();
    STAmount const smallest = iouEur(STAmount::kMinValue, STAmount::kMinOffset);
    STAmount const smallestUsd = iou(STAmount::kMinValue, STAmount::kMinOffset);

    // 10^-45 x 10^-36 = 10^-81, the smallest IOU, exactly.
    EXPECT_TRUE(productIs(iou(1, -45), iouEur(1, -36), payment, smallest));
    EXPECT_TRUE(productIs(smallestUsd, iouEur(1), payment, smallest));
    EXPECT_TRUE(productIs(drops(1), smallest, payment, smallest));
    // The next product above it is not rounded down to it.
    EXPECT_TRUE(productIs(
        smallestUsd,
        iouEur(1'000'000'000'000'001, -15),
        payment,
        iouEur(1'000'000'000'000'001, STAmount::kMinOffset)));

    // 10^-45 x 10^-37 = 10^-82, one power of ten below.
    EXPECT_TRUE(productIs(iou(1, -45), iouEur(1, -37), payment, smallest));
    // Just below: 10^-81 x 0.9999999999999999
    EXPECT_TRUE(productIs(smallestUsd, iouEur(9'999'999'999'999'999, -16), payment, smallest));
    // 10^-81 x 0.1 = 10^-82
    EXPECT_TRUE(productIs(smallestUsd, iouEur(1, -1), payment, smallest));
    // As far below as two IOUs reach: 10^-81 x 10^-81 = 10^-162.
    EXPECT_TRUE(productIs(smallestUsd, smallest, payment, smallest));
    // Sixteen nines in both operands, still below: 9.999999999999999e-66 x
    // 9.999999999999999e-66 is under 10^-130.
    EXPECT_TRUE(productIs(
        iou(STAmount::kMaxValue, STAmount::kMinOffset + 15),
        iouEur(STAmount::kMaxValue, STAmount::kMinOffset + 15),
        payment,
        smallest));

    // The same answer from arbitrary-precision arithmetic, with the operands
    // in either order.
    Tally tally;
    // The quantity is 10^-45; each price is below 10^-36.
    for (auto const exponent : {-52, -60, -80, STAmount::kMinOffset})
    {
        SCOPED_TRACE(exponent);
        for (auto const mantissa : {std::uint64_t{1'000'000'000'000'000}, STAmount::kMaxValue})
        {
            EXPECT_TRUE(matchesOracle(
                iouOperand(usd(), 1'000'000'000'000'000, -60),
                iouOperand(eur(), mantissa, exponent),
                payment,
                tally));
        }
    }
    // Every one of the eight is below 10^-81 and was rounded up to it.
    EXPECT_EQ(tally.roundedUp, 8);
    EXPECT_EQ(tally.exact, 0);
    EXPECT_EQ(tally.unrepresentable, 0);
}

// A zero or negative quantity or price has no price, in every asset.
TEST(DirectedOfferHelpersGtest, product_rejects_zero_and_negative_operands)
{
    struct Side
    {
        STAmount positive;
        STAmount zero;
        STAmount negative;
    };
    std::vector<Side> const sides{
        {.positive = iou(5), .zero = STAmount{usd()}, .negative = negativeAmount(usd(), 5)},
        {.positive = iouEur(5), .zero = STAmount{eur()}, .negative = negativeAmount(eur(), 5)},
        {.positive = drops(5),
         .zero = STAmount{xrpIssue()},
         .negative = negativeAmount(xrpIssue(), 5)},
        {.positive = units(5), .zero = STAmount{mptA()}, .negative = negativeAmount(mptA(), 5)},
        {.positive = unitsB(5), .zero = STAmount{mptB()}, .negative = negativeAmount(mptB(), 5)},
    };

    for (auto const& quantity : sides)
    {
        for (auto const& price : sides)
        {
            if (quantity.positive.asset() == price.positive.asset())
                continue;

            Asset const payment = price.positive.asset();
            SCOPED_TRACE(to_string(quantity.positive.asset()) + " for " + to_string(payment));

            // The pair has a price when both are positive.
            EXPECT_TRUE(
                directedOfferProduct(quantity.positive, price.positive, payment).has_value());

            EXPECT_TRUE(noProduct(quantity.zero, price.positive, payment));
            EXPECT_TRUE(noProduct(quantity.negative, price.positive, payment));
            EXPECT_TRUE(noProduct(quantity.positive, price.zero, payment));
            EXPECT_TRUE(noProduct(quantity.positive, price.negative, payment));
            EXPECT_TRUE(noProduct(quantity.zero, price.zero, payment));
            // Two negatives do not make a positive price.
            EXPECT_TRUE(noProduct(quantity.negative, price.negative, payment));
        }
    }
}

// At one unit price a larger quantity never costs less than a smaller one,
// and once a quantity is too large to price so is every larger one.
TEST(DirectedOfferHelpersGtest, product_is_monotonic_in_the_quantity)
{
    // 0.001, 0.002, ... 3.000
    std::vector<STAmount> thousandths;
    for (std::uint64_t n = 1; n <= 3'000; ++n)
        thousandths.push_back(iou(n, -3));

    // Three hundred neighbours in the sixteenth digit, upward from 1.
    std::vector<STAmount> neighbours;
    for (std::uint64_t n = 0; n <= 300; ++n)
        neighbours.push_back(iou(STAmount::kMinValue + n, -15));

    // Whole MPT units.
    std::vector<STAmount> whole;
    for (std::uint64_t n = 1; n <= 500; ++n)
        whole.push_back(units(n));

    {
        SCOPED_TRACE("paid in XRP");
        expectNeverCheaper(thousandths, drops(3), xrpIssue());
        expectNeverCheaper(neighbours, drops(999), xrpIssue());
        expectNeverCheaper(neighbours, drops(STAmount::kMaxNativeN / 2), xrpIssue());
        expectNeverCheaper(whole, drops(1), xrpIssue());
    }
    {
        SCOPED_TRACE("paid in an MPT");
        expectNeverCheaper(thousandths, unitsB(7), mptB());
        expectNeverCheaper(neighbours, unitsB(999), mptB());
        expectNeverCheaper(neighbours, unitsB(kMaxMpTokenAmount / 2), mptB());
    }
    {
        SCOPED_TRACE("paid in an IOU");
        expectNeverCheaper(thousandths, iouEur(3'333'333'333'333'333, -16), eur());
        expectNeverCheaper(neighbours, iouEur(9'999'999'999'999'999, -16), eur());
        expectNeverCheaper(whole, iouEur(1'000'000'000'000'001, -15), eur());
    }

    // 10^16, 2 x 10^16, ... at one drop each: priced up to 10^17 and never
    // again after it.
    bool pastMaximum = false;
    for (std::uint64_t n = 1; n <= 30; ++n)
    {
        SCOPED_TRACE(n);
        auto const price = directedOfferProduct(iou(n, 16), drops(1), xrpIssue());
        if (!price)
            pastMaximum = true;
        EXPECT_EQ(price.has_value(), n <= 10);
        EXPECT_EQ(pastMaximum, n > 10);
    }
}

// docs/directed-offer.md: "the price does not depend on which amendments
// select Number precision". The same products come out under every mantissa
// range and every rounding mode Number can be put in.
TEST(DirectedOfferHelpersGtest, product_does_not_depend_on_number_precision_or_rounding)
{
    constexpr std::array<Number::RoundingMode, 4> kModes{
        Number::RoundingMode::ToNearest,
        Number::RoundingMode::TowardsZero,
        Number::RoundingMode::Downward,
        Number::RoundingMode::Upward,
    };
    constexpr std::array<std::uint64_t, 5> kPrices{1, 3, 999, 123'456'789, STAmount::kMaxNativeN};
    constexpr std::array<std::uint64_t, 3> kPriceMantissas{
        3, 3'333'333'333'333'333, 9'999'999'999'999'999};
    constexpr std::array<int, 2> kPriceExponents{-16, 0};

    ASSERT_EQ(MantissaRange::getAllScales().size(), 4u);

    for (auto const scale : MantissaRange::getAllScales())
    {
        NumberMantissaScaleGuard const scaleGuard{scale};
        for (auto const mode : kModes)
        {
            NumberRoundModeGuard const modeGuard{mode};
            SCOPED_TRACE(to_string(scale) + ", " + to_string(mode));

            Tally tally;
            for (auto const mantissa : kIouMantissas)
            {
                for (auto const exponent : kIouExponents)
                {
                    auto const quantity = iouOperand(usd(), mantissa, exponent);
                    for (auto const price : kPrices)
                    {
                        ASSERT_TRUE(matchesOracle(
                            quantity, integralOperand(xrpIssue(), price), xrpIssue(), tally));
                        ASSERT_TRUE(
                            matchesOracle(quantity, integralOperand(mptA(), price), mptA(), tally));
                    }
                    for (auto const priceMantissa : kPriceMantissas)
                    {
                        for (auto const priceExponent : kPriceExponents)
                        {
                            ASSERT_TRUE(matchesOracle(
                                quantity,
                                iouOperand(eur(), priceMantissa, priceExponent),
                                eur(),
                                tally));
                        }
                    }
                }
            }

            // 72 quantities x (10 integral prices + 6 IOU prices).
            EXPECT_EQ(tally.exact + tally.roundedUp + tally.unrepresentable, 1152);
            EXPECT_GT(tally.exact, 100);
            EXPECT_GT(tally.roundedUp, 100);
            EXPECT_GT(tally.unrepresentable, 20);

            // The cases where a rounding mode would show first: a half, a
            // remainder in the last place, and a carry into a new digit.
            EXPECT_TRUE(productIs(iou(5, -1), drops(3), xrpIssue(), drops(2)));
            EXPECT_TRUE(productIs(iou(25, -1), drops(1), xrpIssue(), drops(3)));
            EXPECT_TRUE(productIs(iou(1, -1), units(3), mptA(), units(1)));
            EXPECT_TRUE(productIs(iou(1'000'000'000'000'001, -15), units(1), mptA(), units(2)));
            EXPECT_TRUE(productIs(
                units(7),
                iouEur(3'333'333'333'333'333, -16),
                eur(),
                iouEur(2'333'333'333'333'334, -15)));
            EXPECT_TRUE(productIs(
                iou(9'999'999'999'999'990),
                iouEur(1'000'000'000'000'001, -15),
                eur(),
                iouEur(1'000'000'000'000'000, 1)));
            EXPECT_TRUE(productIs(
                iou(4'016'973'144'399'101, -1), units(22'961), mptA(), units(kMaxMpTokenAmount)));
            EXPECT_TRUE(noProduct(iou(7'192'834'778'799'638, -1), units(12'823), mptA()));
        }
    }
}

//------------------------------------------------------------------------------
// directedOfferPrice

// A quantity below the first tier's MinQuantity cannot be bought.
TEST(DirectedOfferHelpersGtest, price_below_the_first_tier_is_insufficient_payment)
{
    Asset const xrp = xrpIssue();

    auto const tiers = makeTiers({
        {.minQuantity = iou(10), .unitPrice = drops(5)},
        {.minQuantity = iou(100), .unitPrice = drops(4)},
    });

    // The IOU just below 10, and far below.
    EXPECT_TRUE(priceFails(tiers, iou(9'999'999'999'999'999, -15), xrp, tecINSUFFICIENT_PAYMENT));
    EXPECT_TRUE(priceFails(tiers, iou(1), xrp, tecINSUFFICIENT_PAYMENT));
    EXPECT_TRUE(priceFails(
        tiers, iou(STAmount::kMinValue, STAmount::kMinOffset), xrp, tecINSUFFICIENT_PAYMENT));
    EXPECT_TRUE(priceFails(tiers, STAmount{usd()}, xrp, tecINSUFFICIENT_PAYMENT));

    // The first tier starts at its MinQuantity.
    EXPECT_TRUE(priceIs(tiers, iou(10), xrp, drops(50)));

    // An integral sold asset: one unit short of the first tier.
    auto const mptTiers = makeTiers({{.minQuantity = units(5), .unitPrice = drops(3)}});
    EXPECT_TRUE(priceFails(mptTiers, units(4), xrp, tecINSUFFICIENT_PAYMENT));
    EXPECT_TRUE(priceFails(mptTiers, units(1), xrp, tecINSUFFICIENT_PAYMENT));
    EXPECT_TRUE(priceIs(mptTiers, units(5), xrp, drops(15)));

    // No tiers, no price.
    STArray const none{sfPriceTiers};
    EXPECT_TRUE(priceFails(none, iou(10), xrp, tecINSUFFICIENT_PAYMENT));
}

// The example in docs/directed-offer.md: the tier with the largest
// MinQuantity not above the quantity prices the whole purchase.
TEST(DirectedOfferHelpersGtest, price_uses_the_tier_the_quantity_falls_in)
{
    Asset const payment = eur();

    auto const tiers = makeTiers({
        {.minQuantity = iou(1), .unitPrice = iouEur(10)},
        {.minQuantity = iou(10), .unitPrice = iouEur(9)},
        {.minQuantity = iou(20), .unitPrice = iouEur(8)},
    });

    // The three rows of the table in the document.
    EXPECT_TRUE(priceIs(tiers, iou(5), payment, iouEur(50)));
    EXPECT_TRUE(priceIs(tiers, iou(10), payment, iouEur(90)));
    EXPECT_TRUE(priceIs(tiers, iou(25), payment, iouEur(200)));

    // Below the first tier.
    EXPECT_TRUE(
        priceFails(tiers, iou(9'999'999'999'999'999, -16), payment, tecINSUFFICIENT_PAYMENT));

    // Each boundary belongs to the tier that starts there, and the IOU just
    // below it to the tier before.
    EXPECT_TRUE(priceIs(tiers, iou(1), payment, iouEur(10)));
    // 9.999999999999999 x 10
    EXPECT_TRUE(priceIs(
        tiers, iou(9'999'999'999'999'999, -15), payment, iouEur(9'999'999'999'999'999, -14)));
    // 19.99999999999999 x 9 = 179.99999999999991, rounded up to 16 digits.
    EXPECT_TRUE(priceIs(tiers, iou(1'999'999'999'999'999, -14), payment, iouEur(180)));
    EXPECT_TRUE(priceIs(tiers, iou(20), payment, iouEur(160)));

    // The last tier has no upper end.
    EXPECT_TRUE(priceIs(tiers, iou(1, 9), payment, iouEur(8, 9)));

    // The whole quantity is charged at one tier, so one more unit can lower
    // the total.
    EXPECT_TRUE(priceIs(tiers, iou(9), payment, iouEur(90)));
    EXPECT_TRUE(priceIs(tiers, iou(19), payment, iouEur(171)));
    EXPECT_TRUE(priceIs(tiers, iou(21), payment, iouEur(168)));
}

// With the most tiers an offer can carry, every boundary selects the tier
// that starts there and the unit before it selects the tier below.
TEST(DirectedOfferHelpersGtest, price_at_every_boundary_of_eight_tiers)
{
    static_assert(kMaxDirectedOfferTiers == 8);
    static_assert(kMaxDirectedOfferCounterparties == 8);

    Asset const xrp = xrpIssue();

    // Tier i starts at 2^i units and charges 100 - i drops a unit.
    STArray tiers{sfPriceTiers};
    for (std::uint64_t i = 0; i < kMaxDirectedOfferTiers; ++i)
    {
        tiers.push_back(STObject::makeInnerObject(sfPriceTier));
        STObject& tier = tiers.back();
        tier[sfMinQuantity] = units(std::uint64_t{1} << i);
        tier[sfUnitPrice] = drops(100 - i);
    }
    ASSERT_EQ(tiers.size(), kMaxDirectedOfferTiers);

    EXPECT_TRUE(priceFails(tiers, STAmount{mptA()}, xrp, tecINSUFFICIENT_PAYMENT));

    for (std::uint64_t i = 0; i < kMaxDirectedOfferTiers; ++i)
    {
        SCOPED_TRACE(i);
        std::uint64_t const boundary = std::uint64_t{1} << i;

        EXPECT_TRUE(priceIs(tiers, units(boundary), xrp, drops(boundary * (100 - i))));
        if (i > 0)
        {
            EXPECT_TRUE(
                priceIs(tiers, units(boundary - 1), xrp, drops((boundary - 1) * (101 - i))));
        }
    }

    // Anything from 128 units up is in the last tier, at 93 drops.
    EXPECT_TRUE(priceIs(tiers, units(129), xrp, drops(129 * 93)));
    EXPECT_TRUE(priceIs(tiers, units(1'000'000), xrp, drops(93'000'000)));
}

// The tier price is rounded up in the seller's favour, in drops and in MPT
// units.
TEST(DirectedOfferHelpersGtest, price_rounds_up_in_the_sellers_favour)
{
    // 0.5 USD at 3 drops each is 1.5 drops.
    auto const forXrp = makeTiers({{.minQuantity = iou(1, -1), .unitPrice = drops(3)}});
    EXPECT_TRUE(priceIs(forXrp, iou(5, -1), xrpIssue(), drops(2)));
    EXPECT_TRUE(priceIs(forXrp, iou(1, -1), xrpIssue(), drops(1)));
    EXPECT_TRUE(priceIs(forXrp, iou(1), xrpIssue(), drops(3)));

    // 0.5 USD at 7 units each is 3.5 units.
    auto const forMpt = makeTiers({
        {.minQuantity = iou(1, -1), .unitPrice = units(7)},
        {.minQuantity = iou(1), .unitPrice = units(5)},
    });
    EXPECT_TRUE(priceIs(forMpt, iou(5, -1), mptA(), units(4)));
    // 1.5 USD at 5 units each is 7.5 units.
    EXPECT_TRUE(priceIs(forMpt, iou(15, -1), mptA(), units(8)));

    // 7 units at a third of a EUR each is 2.3333333333333331, which needs a
    // seventeenth digit.
    auto const forIou =
        makeTiers({{.minQuantity = units(1), .unitPrice = iouEur(3'333'333'333'333'333, -16)}});
    EXPECT_TRUE(priceIs(forIou, units(7), eur(), iouEur(2'333'333'333'333'334, -15)));
    EXPECT_TRUE(priceIs(forIou, units(3), eur(), iouEur(9'999'999'999'999'999, -16)));
}

// A price too large for the payment asset to represent is tecPRECISION_LOSS,
// one below the smallest IOU amount rounds up to it, and only the tier the
// quantity falls in is priced.
TEST(DirectedOfferHelpersGtest, price_that_cannot_be_represented_is_precision_loss)
{
    // An MPT sold for an MPT: 4 x 10^9 units at 5 x 10^9 each is 2 x 10^19.
    auto const forMpt = makeTiers({{.minQuantity = unitsB(1), .unitPrice = units(5'000'000'000)}});
    EXPECT_TRUE(priceFails(forMpt, unitsB(4'000'000'000), mptA(), tecPRECISION_LOSS));
    EXPECT_TRUE(priceIs(forMpt, unitsB(1'000'000'000), mptA(), units(5'000'000'000'000'000'000)));

    // An IOU sold for XRP: 10^10 at 10^8 drops each is 10^18 drops.
    auto const forXrp = makeTiers({{.minQuantity = iou(1), .unitPrice = drops(100'000'000)}});
    EXPECT_TRUE(priceFails(forXrp, iou(1, 10), xrpIssue(), tecPRECISION_LOSS));
    EXPECT_TRUE(priceIs(forXrp, iou(1, 9), xrpIssue(), drops(STAmount::kMaxNativeN)));

    // An IOU sold for an IOU: 10^16 at 10^80 each is 10^96.
    auto const forIou = makeTiers({{.minQuantity = iou(1), .unitPrice = iouEur(1, 80)}});
    EXPECT_TRUE(priceFails(forIou, iou(1, 16), eur(), tecPRECISION_LOSS));
    EXPECT_TRUE(
        priceIs(forIou, iou(1, 15), eur(), iouEur(STAmount::kMinValue, STAmount::kMaxOffset)));

    // Below the smallest IOU there is no such failure: 10^-45 at 10^-37 each
    // is 10^-82, and costs the smallest IOU amount, as 10^-44 does exactly.
    auto const tiny = makeTiers({{.minQuantity = iou(1, -45), .unitPrice = iouEur(1, -37)}});
    STAmount const smallest = iouEur(STAmount::kMinValue, STAmount::kMinOffset);
    EXPECT_TRUE(priceIs(tiny, iou(1, -45), eur(), smallest));
    EXPECT_TRUE(priceIs(tiny, iou(5, -45), eur(), smallest));
    EXPECT_TRUE(priceIs(tiny, iou(1, -44), eur(), smallest));
    EXPECT_TRUE(priceIs(tiny, iou(11, -45), eur(), iouEur(1'100'000'000'000'000, -96)));

    // Only the selected tier matters: the first tier cannot price 2, the
    // second prices 10.
    auto const mixed = makeTiers({
        {.minQuantity = iou(1), .unitPrice = drops(STAmount::kMaxNativeN)},
        {.minQuantity = iou(10), .unitPrice = drops(1)},
    });
    EXPECT_TRUE(priceIs(mixed, iou(1), xrpIssue(), drops(STAmount::kMaxNativeN)));
    EXPECT_TRUE(priceFails(mixed, iou(2), xrpIssue(), tecPRECISION_LOSS));
    EXPECT_TRUE(priceIs(mixed, iou(10), xrpIssue(), drops(10)));

    // A quantity below the first tier is refused for that, whatever its price
    // would be.
    EXPECT_TRUE(priceFails(mixed, iou(5, -1), xrpIssue(), tecINSUFFICIENT_PAYMENT));
}

//------------------------------------------------------------------------------
// isValidDirectedOfferAmount

// Any positive amount of XRP, an IOU or an MPT can be locked or paid, up to
// the largest each can hold.
TEST(DirectedOfferHelpersGtest, valid_amount_accepts_positive_amounts)
{
    EXPECT_TRUE(isValidDirectedOfferAmount(drops(1)));
    EXPECT_TRUE(isValidDirectedOfferAmount(drops(STAmount::kMaxNativeN)));

    EXPECT_TRUE(isValidDirectedOfferAmount(iou(1)));
    EXPECT_TRUE(isValidDirectedOfferAmount(iou(STAmount::kMinValue, STAmount::kMinOffset)));
    EXPECT_TRUE(isValidDirectedOfferAmount(iou(STAmount::kMaxValue, STAmount::kMaxOffset)));

    EXPECT_TRUE(isValidDirectedOfferAmount(units(1)));
    EXPECT_TRUE(isValidDirectedOfferAmount(units(kMaxMpTokenAmount)));
}

// Zero, a negative amount and an IOU in the reserved currency code are
// refused.
TEST(DirectedOfferHelpersGtest, valid_amount_rejects_zero_negative_and_bad_currency)
{
    EXPECT_FALSE(isValidDirectedOfferAmount(STAmount{xrpIssue()}));
    EXPECT_FALSE(isValidDirectedOfferAmount(STAmount{usd()}));
    EXPECT_FALSE(isValidDirectedOfferAmount(STAmount{mptA()}));

    EXPECT_FALSE(isValidDirectedOfferAmount(negativeAmount(xrpIssue(), 1)));
    EXPECT_FALSE(isValidDirectedOfferAmount(negativeAmount(usd(), 1)));
    EXPECT_FALSE(isValidDirectedOfferAmount(negativeAmount(mptA(), 1)));
    EXPECT_FALSE(isValidDirectedOfferAmount(negativeAmount(mptA(), kMaxMpTokenAmount)));

    Issue const bad{badCurrency(), AccountID{1}};
    EXPECT_FALSE(isValidDirectedOfferAmount(STAmount{bad, std::uint64_t{1}}));
    EXPECT_FALSE(isValidDirectedOfferAmount(STAmount{bad}));
}

// An MPT amount above the protocol maximum is refused: the raw 64-bit value
// is compared, so 2^63 and above do not wrap into a negative or a small
// amount. Such an amount cannot be built through the checked constructors,
// but the wire format has room for it.
TEST(DirectedOfferHelpersGtest, valid_amount_rejects_mpt_above_the_maximum)
{
    STAmount const atMaximum{mptA(), kMaxMpTokenAmount, 0, false, STAmount::Unchecked{}};
    EXPECT_TRUE(isValidDirectedOfferAmount(atMaximum));

    STAmount const oneAbove{mptA(), kMaxMpTokenAmount + 1, 0, false, STAmount::Unchecked{}};
    EXPECT_FALSE(isValidDirectedOfferAmount(oneAbove));

    STAmount const allBits{mptA(), 0xFFFF'FFFF'FFFF'FFFFull, 0, false, STAmount::Unchecked{}};
    EXPECT_FALSE(isValidDirectedOfferAmount(allBits));
}

//------------------------------------------------------------------------------
// checkDirectedOfferQuantity

// A quantity must be in the sold asset: same currency and same issuer, or
// the same MPT issuance.
TEST(DirectedOfferHelpersGtest, quantity_in_another_asset_is_wrong_asset)
{
    auto const j = nullJournal();

    SLE const iouOffer = makeOffer(iou(100));
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iouEur(1), j), tecWRONG_ASSET);
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, drops(1), j), tecWRONG_ASSET);
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, units(1), j), tecWRONG_ASSET);
    // The same currency code from another issuer.
    Issue const otherUsd{toCurrency("USD"), AccountID{2}};
    EXPECT_EQ(
        checkDirectedOfferQuantity(iouOffer, STAmount{otherUsd, std::uint64_t{1}}, j),
        tecWRONG_ASSET);

    SLE const mptOffer = makeOffer(units(100));
    EXPECT_EQ(checkDirectedOfferQuantity(mptOffer, unitsB(1), j), tecWRONG_ASSET);
    EXPECT_EQ(checkDirectedOfferQuantity(mptOffer, iou(1), j), tecWRONG_ASSET);
    EXPECT_EQ(checkDirectedOfferQuantity(mptOffer, drops(1), j), tecWRONG_ASSET);

    SLE const xrpOffer = makeOffer(drops(100));
    EXPECT_EQ(checkDirectedOfferQuantity(xrpOffer, iou(1), j), tecWRONG_ASSET);
    EXPECT_EQ(checkDirectedOfferQuantity(xrpOffer, units(1), j), tecWRONG_ASSET);

    // The wrong asset is reported before the amount is looked at.
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iouEur(1'000), j), tecWRONG_ASSET);
}

// Any quantity up to what is left can be taken; one step more cannot.
TEST(DirectedOfferHelpersGtest, quantity_up_to_the_remainder_is_allowed)
{
    auto const j = nullJournal();

    SLE const iouOffer = makeOffer(iou(100));
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iou(100), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iou(5, -1), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iou(9'999, -2), j), tesSUCCESS);
    // 100.0000000000001
    EXPECT_EQ(
        checkDirectedOfferQuantity(iouOffer, iou(1'000'000'000'000'001, -13), j),
        tecINSUFFICIENT_FUNDS);
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iou(1, 9), j), tecINSUFFICIENT_FUNDS);

    SLE const mptOffer = makeOffer(units(100));
    EXPECT_EQ(checkDirectedOfferQuantity(mptOffer, units(1), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(mptOffer, units(100), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(mptOffer, units(101), j), tecINSUFFICIENT_FUNDS);

    SLE const xrpOffer = makeOffer(drops(100));
    EXPECT_EQ(checkDirectedOfferQuantity(xrpOffer, drops(1), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(xrpOffer, drops(100), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(xrpOffer, drops(101), j), tecINSUFFICIENT_FUNDS);
}

// An IOU quantity too small for the sixteen digits of what is left would be
// lost in the subtraction, so it is refused; integral assets subtract
// exactly at any size.
TEST(DirectedOfferHelpersGtest, quantity_the_remainder_cannot_give_up_exactly_is_precision_loss)
{
    auto const j = nullJournal();

    // 10^17 - 1 needs seventeen digits.
    SLE const iouOffer = makeOffer(iou(1, 17));
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iou(1), j), tecPRECISION_LOSS);
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iou(1, -3), j), tecPRECISION_LOSS);
    // 10^17 - 10 = 9999999999999999 x 10 does not.
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iou(10), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iou(1, 16), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(iouOffer, iou(1, 17), j), tesSUCCESS);

    SLE const mptOffer = makeOffer(units(kMaxMpTokenAmount));
    EXPECT_EQ(checkDirectedOfferQuantity(mptOffer, units(1), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(mptOffer, units(kMaxMpTokenAmount - 1), j), tesSUCCESS);
    EXPECT_EQ(checkDirectedOfferQuantity(mptOffer, units(kMaxMpTokenAmount), j), tesSUCCESS);

    SLE const xrpOffer = makeOffer(drops(STAmount::kMaxNativeN));
    EXPECT_EQ(checkDirectedOfferQuantity(xrpOffer, drops(1), j), tesSUCCESS);
    EXPECT_EQ(
        checkDirectedOfferQuantity(xrpOffer, drops(STAmount::kMaxNativeN - 1), j), tesSUCCESS);
}

// "No value is made or lost": over a table of IOU remainders and quantities,
// a quantity that is allowed leaves exactly the difference behind, and one
// whose difference an IOU cannot hold is refused. Checked against
// arbitrary-precision arithmetic under every mantissa range Number can be in,
// because the remainder is computed with Number.
TEST(DirectedOfferHelpersGtest, quantity_is_allowed_only_when_the_remainder_is_exact)
{
    auto const j = nullJournal();

    constexpr std::array<std::uint64_t, 6> kAvailableMantissas{
        1'000'000'000'000'000,
        1'000'000'000'000'001,
        2'000'000'000'000'000,
        5'000'000'000'000'005,
        9'999'999'999'999'990,
        9'999'999'999'999'999,
    };
    // From about 1 to about 10^17.
    constexpr std::array<int, 4> kAvailableExponents{-15, -14, 0, 2};

    for (auto const scale : MantissaRange::getAllScales())
    {
        NumberMantissaScaleGuard const scaleGuard{scale};
        SCOPED_TRACE(to_string(scale));

        int allowed = 0;
        int tooMuch = 0;
        int inexact = 0;
        int refusedThoughExact = 0;
        for (auto const availableMantissa : kAvailableMantissas)
        {
            for (auto const availableExponent : kAvailableExponents)
            {
                STAmount const available = iou(availableMantissa, availableExponent);
                cpp_rational const exactAvailable = decimal(availableMantissa, availableExponent);
                SLE const offer = makeOffer(available);
                for (auto const mantissa : kIouMantissas)
                {
                    for (auto const exponent : kIouExponents)
                    {
                        STAmount const quantity = iou(mantissa, exponent);
                        SCOPED_TRACE(quantity.getFullText() + " of " + available.getFullText());

                        cpp_rational const exactQuantity = decimal(mantissa, exponent);
                        cpp_rational const exact = exactAvailable - exactQuantity;
                        TER const result = checkDirectedOfferQuantity(offer, quantity, j);

                        if (exact < 0)
                        {
                            EXPECT_EQ(result, tecINSUFFICIENT_FUNDS);
                            ++tooMuch;
                            continue;
                        }
                        if (!iouHoldsExactly(exact))
                        {
                            EXPECT_EQ(result, tecPRECISION_LOSS);
                            ++inexact;
                            continue;
                        }

                        // What the ledger would leave in the offer, and what
                        // it would say was taken.
                        STAmount const left = available - quantity;
                        STAmount const taken = available - left;

                        if (isTesSuccess(result))
                        {
                            // Nothing made, nothing lost.
                            EXPECT_EQ(exactValue(left), exact);
                            EXPECT_EQ(exactValue(taken), exactQuantity);
                            ++allowed;
                            continue;
                        }

                        // A remainder an IOU could hold is refused only when
                        // the ledger's own subtraction cannot produce it, or
                        // cannot get the quantity back from it.
                        EXPECT_EQ(result, tecPRECISION_LOSS);
                        EXPECT_TRUE(
                            exactValue(left) != exact ||
                            exactValue(taken) != exactAvailable - exactValue(left));
                        ++refusedThoughExact;
                    }
                }
            }
        }

        // 24 remainders x 72 quantities, with each outcome well represented.
        EXPECT_EQ(allowed + tooMuch + inexact + refusedThoughExact, 1728);
        EXPECT_GT(allowed, 200);
        EXPECT_GT(tooMuch, 200);
        EXPECT_GT(inexact, 200);

        // With the sixteen-digit Number of the Small range a subtraction that
        // drops to the decade below loses its last digit, so a few quantities
        // are refused though the remainder could be held. Every other range
        // subtracts exactly, and refuses nothing it could allow.
        if (scale == MantissaRange::MantissaScale::Small)
        {
            EXPECT_LT(refusedThoughExact, allowed / 10);
        }
        else
        {
            EXPECT_EQ(refusedThoughExact, 0);
        }

        // All but the last 10^-96 of the smallest amounts: the difference is
        // below what an IOU can hold, so it cannot be left behind.
        SLE const smallest = makeOffer(iou(1'000'000'000'000'001, STAmount::kMinOffset));
        EXPECT_EQ(
            checkDirectedOfferQuantity(smallest, iou(STAmount::kMinValue, STAmount::kMinOffset), j),
            tecPRECISION_LOSS);
        EXPECT_EQ(
            checkDirectedOfferQuantity(
                smallest, iou(1'000'000'000'000'001, STAmount::kMinOffset), j),
            tesSUCCESS);
    }
}

//------------------------------------------------------------------------------
// isDirectedOfferBuyer

// Only the accounts an offer names in Counterparties may buy from it; the
// seller is not one of them.
TEST(DirectedOfferHelpersGtest, buyer_must_be_a_named_counterparty)
{
    TxTest const env;
    ReadView const& view = env.getClosedLedger();

    SLE offer = makeOffer(iou(100));
    STArray counterparties{sfCounterparties};
    for (std::uint64_t n = 1; n <= kMaxDirectedOfferCounterparties; ++n)
    {
        counterparties.push_back(STObject::makeInnerObject(sfCounterpartyEntry));
        counterparties.back()[sfAccount] = AccountID{100 + n};
    }
    offer.setFieldArray(sfCounterparties, counterparties);

    // Every one of the eight, the first and the last included.
    for (std::uint64_t n = 1; n <= kMaxDirectedOfferCounterparties; ++n)
    {
        SCOPED_TRACE(n);
        EXPECT_TRUE(isDirectedOfferBuyer(view, offer, AccountID{100 + n}));
    }

    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, AccountID{100}));
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, AccountID{109}));
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, seller()));
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, AccountID{}));
}

// An offer open to a permissioned domain admits no one when the domain is
// not in the ledger.
TEST(DirectedOfferHelpersGtest, buyer_of_a_missing_domain_is_refused)
{
    TxTest const env;
    ReadView const& view = env.getClosedLedger();

    SLE offer = makeOffer(iou(100));
    offer[sfDomainID] = UInt256{7};

    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, AccountID{101}));
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, seller()));
}

// An offer open to a permissioned domain admits the domain's owner and every
// account holding an accepted, unexpired credential the domain accepts, and
// no one else. The ledger entries are built by hand.
TEST(DirectedOfferHelpersGtest, buyer_of_a_domain_must_be_a_member)
{
    // Two closed ledgers, so the parent close time is past the epoch and a
    // credential can have expired before it.
    TxTest env;
    env.close();
    env.close();
    ApplyViewImpl view{&env.getClosedLedger(), TapNone};

    AccountID const owner{50};
    AccountID const issuer{51};
    AccountID const otherIssuer{52};
    AccountID const member{60};
    AccountID const lastSecond{61};
    AccountID const notAccepted{62};
    AccountID const lapsed{63};
    AccountID const wrongIssuer{64};
    AccountID const wrongType{65};
    AccountID const stranger{66};

    std::string const kyc = "KYC";
    std::string const aml = "AML";
    auto const slice = [](std::string const& text) { return Slice{text.data(), text.size()}; };

    // A domain that accepts one credential: KYC from the issuer.
    Keylet const domainKeylet = keylet::permissionedDomain(owner, SeqProxy::rawSequence(7));
    {
        auto const domain = std::make_shared<SLE>(domainKeylet);
        (*domain)[sfOwner] = owner;
        (*domain)[sfSequence] = 7;
        STArray accepted{sfAcceptedCredentials};
        accepted.push_back(STObject::makeInnerObject(sfCredential));
        accepted.back()[sfIssuer] = issuer;
        accepted.back()[sfCredentialType] = slice(kyc);
        domain->setFieldArray(sfAcceptedCredentials, accepted);
        view.insert(domain);
    }

    std::uint32_t const now = view.header().parentCloseTime.time_since_epoch().count();
    ASSERT_GT(now, 1u);

    auto const addCredential = [&](AccountID const& subject,
                                   AccountID const& from,
                                   std::string const& type,
                                   bool accepted,
                                   std::optional<std::uint32_t> expiration) {
        auto const credential =
            std::make_shared<SLE>(keylet::credential(subject, from, slice(type)));
        (*credential)[sfSubject] = subject;
        (*credential)[sfIssuer] = from;
        (*credential)[sfCredentialType] = slice(type);
        if (accepted)
            credential->setFlag(lsfAccepted);
        if (expiration)
            (*credential)[sfExpiration] = *expiration;
        view.insert(credential);
    };
    addCredential(member, issuer, kyc, true, std::nullopt);
    // Expires at the close time of the parent ledger: still good.
    addCredential(lastSecond, issuer, kyc, true, now);
    addCredential(notAccepted, issuer, kyc, false, std::nullopt);
    addCredential(lapsed, issuer, kyc, true, now - 1);
    addCredential(wrongIssuer, otherIssuer, kyc, true, std::nullopt);
    addCredential(wrongType, issuer, aml, true, std::nullopt);

    SLE offer = makeOffer(iou(100));
    offer[sfDomainID] = domainKeylet.key;

    EXPECT_TRUE(isDirectedOfferBuyer(view, offer, owner));
    EXPECT_TRUE(isDirectedOfferBuyer(view, offer, member));
    EXPECT_TRUE(isDirectedOfferBuyer(view, offer, lastSecond));

    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, notAccepted));
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, lapsed));
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, wrongIssuer));
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, wrongType));
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, stranger));
    // Issuing the credential does not make the issuer a member, and the
    // seller is not one either: the domain says who may buy.
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, issuer));
    EXPECT_FALSE(isDirectedOfferBuyer(view, offer, seller()));

    // The same accounts against another domain ID, and against the ledger
    // the entries were never written to.
    SLE elsewhere = makeOffer(iou(100));
    elsewhere[sfDomainID] = keylet::permissionedDomain(owner, SeqProxy::rawSequence(8)).key;
    EXPECT_FALSE(isDirectedOfferBuyer(view, elsewhere, owner));
    EXPECT_FALSE(isDirectedOfferBuyer(view, elsewhere, member));
    EXPECT_FALSE(isDirectedOfferBuyer(env.getClosedLedger(), offer, owner));
    EXPECT_FALSE(isDirectedOfferBuyer(env.getClosedLedger(), offer, member));

    // A list of counterparties is read on its own terms: a member of some
    // domain is not a buyer unless it is named.
    SLE listed = makeOffer(iou(100));
    STArray counterparties{sfCounterparties};
    counterparties.push_back(STObject::makeInnerObject(sfCounterpartyEntry));
    counterparties.back()[sfAccount] = stranger;
    listed.setFieldArray(sfCounterparties, counterparties);
    EXPECT_TRUE(isDirectedOfferBuyer(view, listed, stranger));
    EXPECT_FALSE(isDirectedOfferBuyer(view, listed, owner));
    EXPECT_FALSE(isDirectedOfferBuyer(view, listed, member));
}

//------------------------------------------------------------------------------
// directedOfferFeaturesEnabled

// The lock and release need all seven of the amendments the document lists;
// with any one missing they are not enabled.
TEST(DirectedOfferHelpersGtest, features_enabled_needs_every_prerequisite)
{
    using Presets = std::unordered_set<UInt256, beast::Uhash<>>;

    Presets const all{
        featureTokenEscrow,
        featureMPTokensV1,
        fixTokenEscrowV1,
        fixCleanup3_1_3,
        fixCleanup3_2_0,
        fixCleanup3_4_0,
        fixCleanup3_5_0,
    };
    ASSERT_EQ(all.size(), 7u);

    // Rules keeps a reference to its presets, so each set outlives its Rules.
    {
        Rules const rules{all};
        EXPECT_TRUE(directedOfferFeaturesEnabled(rules));
    }

    for (auto const& feature : all)
    {
        SCOPED_TRACE(featureToName(feature));
        Presets without = all;
        without.erase(feature);
        Rules const rules{without};
        EXPECT_FALSE(directedOfferFeaturesEnabled(rules));
    }

    // The DirectedOffer amendment alone does not stand in for them.
    {
        Presets const only{featureDirectedOffer};
        Rules const rules{only};
        EXPECT_FALSE(directedOfferFeaturesEnabled(rules));
    }
    {
        Presets const none;
        Rules const rules{none};
        EXPECT_FALSE(directedOfferFeaturesEnabled(rules));
    }
}

}  // namespace xrpl::test
