#include <test/jtx/Account.h>
#include <test/jtx/Env.h>
#include <test/jtx/JTx.h>
#include <test/jtx/TestHelpers.h>
#include <test/jtx/amount.h>
#include <test/jtx/balance.h>  // IWYU pragma: keep
#include <test/jtx/directed_offer.h>
#include <test/jtx/flags.h>
#include <test/jtx/mpt.h>
#include <test/jtx/pay.h>
#include <test/jtx/ter.h>
#include <test/jtx/trust.h>
#include <test/jtx/txflags.h>
#include <test/jtx/utility.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/beast/unit_test/suite.h>
#include <xrpl/json/json_value.h>
#include <xrpl/ledger/ApplyView.h>
#include <xrpl/ledger/OpenView.h>
#include <xrpl/protocol/AccountID.h>
#include <xrpl/protocol/Feature.h>
#include <xrpl/protocol/Indexes.h>
#include <xrpl/protocol/Issue.h>
#include <xrpl/protocol/Keylet.h>
#include <xrpl/protocol/MPTIssue.h>
#include <xrpl/protocol/Protocol.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STAmount.h>
#include <xrpl/protocol/STIssue.h>
#include <xrpl/protocol/STObject.h>
#include <xrpl/protocol/STTx.h>
#include <xrpl/protocol/TER.h>
#include <xrpl/protocol/TxFlags.h>
#include <xrpl/protocol/UintTypes.h>
#include <xrpl/protocol/XRPAmount.h>
#include <xrpl/tx/apply.h>
#include <xrpl/tx/applySteps.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace xrpl::test {

/*
    Every refusal the four DirectedOffer transactions make before they look at
    balances or issuer controls: each return of each preflight, and the first
    preclaim checks (an entry that is missing or of another type, a quantity
    the offer cannot give, an Expiration already reached, a counterparty that
    does not exist).

    A tem result and a failure to build the transaction look the same to
    Env, which reports temMALFORMED for a transaction it could not build. So
    every refusal here goes through refuse(), which first asserts that the
    transaction was built and so reached the transaction engine.
*/
class DirectedOfferMalformed_test : public beast::unit_test::Suite
{
    // An issuer that lets its USD be locked, a seller holding 1'000 USD, and
    // two buyers with empty USD lines. Nobody holds EUR.
    struct Setup
    {
        jtx::Account gw{"gw"};
        jtx::Account alice{"alice"};
        jtx::Account bob{"bob"};
        jtx::Account carol{"carol"};
        jtx::IOU usd = gw["USD"];
        jtx::IOU eur = gw["EUR"];

        explicit Setup(jtx::Env& env)
        {
            using namespace jtx;
            env.fund(XRP(10'000), gw, alice, bob, carol);
            env.close();
            env(fset(gw, asfAllowTrustLineLocking));
            env.close();
            env.trust(usd(100'000), alice, bob, carol);
            env.close();
            env(pay(gw, alice, usd(1'000)));
            env.close();
        }
    };

    // What a refused transaction can change for the account that sent it.
    struct AccountState
    {
        std::uint32_t seq;
        std::uint32_t owners;
        XRPAmount xrp;
    };

    static XRPAmount
    xrpBalance(jtx::Env& env, jtx::Account const& account)
    {
        return env.balance(account).value().xrp();
    }

    static AccountState
    stateOf(jtx::Env& env, jtx::Account const& account)
    {
        return {env.seq(account), env.ownerCount(account), xrpBalance(env, account)};
    }

    // Asserts that, since `before`, the account sent `claimed` transactions
    // that each took a sequence and a fee, and nothing else about it changed.
    // A tem result takes neither; a tec result takes both. Neither creates
    // or removes an entry the account owns.
    void
    expectFeesOnly(
        jtx::Env& env,
        jtx::Account const& account,
        AccountState const& before,
        std::uint32_t claimed)
    {
        XRPAmount const fee = env.current()->fees().base;
        XRPAmount const expectedXrp = before.xrp - XRPAmount{fee.drops() * claimed};
        BEAST_EXPECTS(
            env.seq(account) == before.seq + claimed,
            account.name() + " sequence " + std::to_string(env.seq(account)));
        BEAST_EXPECTS(
            env.ownerCount(account) == before.owners,
            account.name() + " owners " + std::to_string(env.ownerCount(account)));
        BEAST_EXPECTS(
            xrpBalance(env, account) == expectedXrp,
            account.name() + " XRP " + to_string(xrpBalance(env, account)));
    }

    // Asserts that the offer or bid at `entry` exists and still locks
    // `expected`.
    void
    expectAmount(jtx::Env& env, Keylet const& entry, STAmount const& expected)
    {
        auto const sle = env.le(entry);
        if (!BEAST_EXPECT(sle))
            return;
        STAmount const amount = sle->at(sfAmount);
        BEAST_EXPECTS(amount == expected, amount.getFullText());
    }

    // Submits `jv` expecting `expected` from the transaction engine. Fails
    // if the transaction could not be built, because Env would then report
    // temMALFORMED without the engine having seen it.
    template <class... FN>
    void
    refuse(
        jtx::Env& env,
        TER const& expected,
        jtx::WithSourceLocation<json::Value> jv,
        FN const&... fN)
    {
        auto const jt = env.jt(std::move(jv.value), fN..., jtx::Ter(expected));
        if (!BEAST_EXPECTS(
                jt.stx != nullptr,
                "transaction could not be built, line " + std::to_string(jv.loc.line())))
            return;
        env.submit(jt, jv.loc);
    }

    // Submits the transaction of `built` after `mutate` has changed it and
    // `signer` has signed it again, expecting `expected`. For values the JSON
    // parser refuses but the binary format carries: an MPT amount above the
    // maximum, and an Issue in the reserved currency code.
    template <class Mutate>
    void
    refuseRebuilt(
        jtx::Env& env,
        TER const& expected,
        jtx::WithSourceLocation<jtx::JTx> built,
        jtx::Account const& signer,
        Mutate const& mutate)
    {
        jtx::JTx jt = std::move(built.value);
        STObject object = jtx::parse(jt.jv);
        mutate(object);
        STTx tx{std::move(object)};
        tx.sign(signer.pk(), signer.sk());
        jt.stx = std::make_shared<STTx const>(std::move(tx));
        jt.ter = expected;
        env.submit(jt, built.loc);
    }

    static json::Value
    toJson(STAmount const& amount)
    {
        return amount.getJson(JsonOptions::Values::None);
    }

    // A Counterparties element naming `account`, as the jtx helper builds it.
    static json::Value
    counterpartyEntry(std::string const& account)
    {
        json::Value entry;
        entry[sfAccount] = account;
        json::Value wrapper;
        wrapper[sfCounterpartyEntry] = entry;
        return wrapper;
    }

    // A PriceTiers element, as the jtx helper builds it.
    static json::Value
    priceTier(STAmount const& minQuantity, STAmount const& unitPrice)
    {
        json::Value entry;
        entry[sfMinQuantity] = toJson(minQuantity);
        entry[sfUnitPrice] = toJson(unitPrice);
        json::Value wrapper;
        wrapper[sfPriceTier] = entry;
        return wrapper;
    }

    static json::Value
    arrayOf(std::initializer_list<json::Value> elements)
    {
        json::Value array{json::ValueType::Array};
        for (auto const& element : elements)
            array.append(element);
        return array;
    }

    // An MPT amount one above the protocol maximum, which only the Unchecked
    // constructor and the binary format can make.
    static STAmount
    aboveMaximum(SField const& field, MPTIssue const& issue)
    {
        return STAmount{field, issue, kMaxMpTokenAmount + 1, 0, false, STAmount::Unchecked{}};
    }

    // alice offers bob 10 USD at 10 XRP each, two or more at a time.
    static Keylet
    makeOffer(jtx::Env& env, Setup const& s)
    {
        using namespace jtx;
        using namespace directed_offer;

        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), xrpIssue(), {{s.usd(2), XRP(10)}}), Counterparties({s.bob}));
        env.close();
        return keylet(s.alice, seq);
    }

    // bob bids 5 XRP for 1 USD of `offer`.
    static Keylet
    makeBid(jtx::Env& env, Setup const& s, Keylet const& offer)
    {
        using namespace jtx;
        using namespace directed_offer;

        auto const seq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(1), XRP(5)));
        env.close();
        return counterKeylet(s.bob, seq);
    }

    // Proves a create is refused when its Amount is not positive or not in a
    // real currency, and when it would be paid in the asset it sells or in the
    // reserved currency.
    void
    testCreateAmount(FeatureBitset features)
    {
        testcase("Create refuses a bad Amount or PaymentAsset");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        IOU const bad{s.gw, badCurrency()};
        auto const before = stateOf(env, s.alice);

        // Nothing to sell: a zero or negative Amount, in an IOU and in XRP.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(0), xrpIssue(), {{s.usd(1), XRP(10)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(-1), xrpIssue(), {{s.usd(1), XRP(10)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, XRP(0), s.usd.issue(), {{drops(1), s.usd(1)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, XRP(-1), s.usd.issue(), {{drops(1), s.usd(1)}}),
            Counterparties({s.bob}));

        // An Amount in the reserved currency code.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, bad(10), xrpIssue(), {{bad(1), XRP(10)}}),
            Counterparties({s.bob}));

        // Paid in the asset it sells: an IOU for itself, and XRP for XRP.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), s.usd.issue(), {{s.usd(1), s.usd(9)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, XRP(10), xrpIssue(), {{XRP(1), drops(1)}}),
            Counterparties({s.bob}));

        // Paid in the reserved currency code. The JSON parser refuses that
        // code in an Issue, so PaymentAsset is replaced after parsing.
        refuseRebuilt(
            env,
            temBAD_CURRENCY,
            env.jt(
                create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), bad(1)}}),
                Counterparties({s.bob})),
            s.alice,
            [&bad](STObject& tx) {
                tx.setFieldIssue(sfPaymentAsset, STIssue{sfPaymentAsset, bad.issue()});
            });
        env.close();

        // No fee, no sequence, no entry, nothing locked.
        expectFeesOnly(env, s.alice, before, 0);
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq)));
    }

    // Proves a create needs 1 to 8 price tiers, each a PriceTier object.
    void
    testCreateTierCount(FeatureBitset features)
    {
        testcase("Create refuses 0 or 9 tiers and a tier of another type");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        auto const before = stateOf(env, s.alice);

        // No tiers.
        refuse(
            env, temMALFORMED, create(s.alice, s.usd(30), xrpIssue(), {}), Counterparties({s.bob}));

        // Nine tiers, in increasing order and each otherwise acceptable.
        std::vector<Tier> nine;
        for (int i = 1; i <= 9; ++i)
            nine.push_back({s.usd(i), XRP(1)});
        refuse(
            env,
            temMALFORMED,
            create(s.alice, s.usd(30), xrpIssue(), nine),
            Counterparties({s.bob}));

        // An element that is a CounterpartyEntry: alone, and after a real
        // tier. The local checks (passesLocalChecks, isArrayElementOkay)
        // refuse an array element that is not the object its array declares,
        // so the submission itself fails and the engine never sees the
        // transaction. One that reaches the engine another way is refused by
        // Transactor::preflight1 with temMALFORMED, which
        // testArrayElementsInEngine pins.
        auto alone = create(s.alice, s.usd(30), xrpIssue(), {});
        alone[sfPriceTiers].append(counterpartyEntry(s.carol.human()));
        refuse(env, telENV_RPC_FAILED, alone, Counterparties({s.bob}));

        auto second = create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(10)}});
        second[sfPriceTiers].append(counterpartyEntry(s.carol.human()));
        refuse(env, telENV_RPC_FAILED, second, Counterparties({s.bob}));
        env.close();

        expectFeesOnly(env, s.alice, before, 0);
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq)));
    }

    // Proves each tier's MinQuantity is positive, in the sold asset and at
    // most Amount, and each UnitPrice is positive, in PaymentAsset and small
    // enough to price the whole Amount.
    void
    testCreateTierAmounts(FeatureBitset features)
    {
        testcase("Create refuses a bad MinQuantity or UnitPrice");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        auto const before = stateOf(env, s.alice);

        // MinQuantity in another asset: XRP, and another IOU.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{XRP(1), XRP(10)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.eur(1), XRP(10)}}),
            Counterparties({s.bob}));

        // MinQuantity zero or negative.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(0), XRP(10)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(-1), XRP(10)}}),
            Counterparties({s.bob}));

        // MinQuantity above Amount: in the only tier, and in a later one.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(31), XRP(10)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(10)}, {s.usd(31), XRP(9)}}),
            Counterparties({s.bob}));

        // UnitPrice in another asset than PaymentAsset: another IOU, and the
        // sold asset.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), s.eur(10)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), s.usd(10)}}),
            Counterparties({s.bob}));

        // UnitPrice zero or negative.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(0)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(-1)}}),
            Counterparties({s.bob}));

        // A UnitPrice at which the whole Amount costs more XRP than exists:
        // 30 x 10^10 XRP, against a maximum of 10^11 XRP.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(1), XRP(10'000'000'000)}}),
            Counterparties({s.bob}));

        // The same against the largest IOU amount. The first tier's own
        // MinQuantity can still be priced: 1 x 9 x 10^95 EUR. The whole
        // Amount cannot: 30 x 9 x 10^95 EUR.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), STAmount{s.eur.issue(), 9, 95}}}),
            Counterparties({s.bob}));
        env.close();

        expectFeesOnly(env, s.alice, before, 0);
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq)));

        // The amounts of the last one are refused for their product alone.
        // Where it can be represented, the same price is well formed, and the
        // create gets as far as finding that alice has no EUR line: 1 USD at
        // 9 x 10^95 EUR.
        refuse(
            env,
            tecNO_LINE,
            create(s.alice, s.usd(1), s.eur.issue(), {{s.usd(1), STAmount{s.eur.issue(), 9, 95}}}),
            Counterparties({s.bob}));

        // Only a product too large is refused. One below the smallest IOU
        // amount rounds up to it, so a tier whose own MinQuantity costs less
        // than that is well formed too: 10^-60 USD at 10^-60 EUR each is
        // 10^-120 EUR, against a smallest EUR amount of 10^-81. So are the
        // same quantity and the same price against 1 of the other.
        refuse(
            env,
            tecNO_LINE,
            create(
                s.alice,
                s.usd(30),
                s.eur.issue(),
                {{STAmount{s.usd.issue(), 1, -60}, STAmount{s.eur.issue(), 1, -60}}}),
            Counterparties({s.bob}));
        refuse(
            env,
            tecNO_LINE,
            create(
                s.alice, s.usd(30), s.eur.issue(), {{STAmount{s.usd.issue(), 1, -60}, s.eur(1)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            tecNO_LINE,
            create(
                s.alice, s.usd(30), s.eur.issue(), {{s.usd(1), STAmount{s.eur.issue(), 1, -60}}}),
            Counterparties({s.bob}));
        env.close();

        // Four fees, and still nothing created or locked.
        expectFeesOnly(env, s.alice, before, 4);
        env.require(Balance(s.alice, s.usd(1'000)));
        for (std::uint32_t i = 0; i < 4; ++i)
            BEAST_EXPECTS(!env.le(keylet(s.alice, before.seq + i)), std::to_string(i));

        // A MinQuantity equal to Amount is allowed.
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), {{s.usd(30), XRP(1)}}), Counterparties({s.bob}));
        env.close();
        expectAmount(env, keylet(s.alice, seq), s.usd(30));
        env.require(Balance(s.alice, s.usd(970)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == before.owners + 1, std::to_string(env.ownerCount(s.alice)));
    }

    // Proves tier quantities must strictly increase.
    void
    testCreateTierOrder(FeatureBitset features)
    {
        testcase("Create refuses tiers that do not increase");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        auto const before = stateOf(env, s.alice);

        // Decreasing.
        refuse(
            env,
            temMALFORMED,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(10), XRP(9)}, {s.usd(1), XRP(10)}}),
            Counterparties({s.bob}));

        // Two tiers at one quantity.
        refuse(
            env,
            temMALFORMED,
            create(s.alice, s.usd(30), xrpIssue(), {{s.usd(5), XRP(9)}, {s.usd(5), XRP(8)}}),
            Counterparties({s.bob}));

        // In order until the last tier.
        refuse(
            env,
            temMALFORMED,
            create(
                s.alice,
                s.usd(30),
                xrpIssue(),
                {{s.usd(1), XRP(10)}, {s.usd(10), XRP(9)}, {s.usd(9), XRP(8)}}),
            Counterparties({s.bob}));
        env.close();

        expectFeesOnly(env, s.alice, before, 0);
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq)));
    }

    // Proves a create names its buyers exactly one way: a list of 1 to 8
    // distinct CounterpartyEntry accounts that are not the seller or the zero
    // account, or a non-zero DomainID.
    void
    testCreateBuyers(FeatureBitset features)
    {
        testcase("Create refuses a bad Counterparties or DomainID");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        std::vector<Tier> const tiers{{s.usd(1), XRP(10)}};
        auto const before = stateOf(env, s.alice);

        // Neither Counterparties nor DomainID, and both.
        refuse(env, temMALFORMED, create(s.alice, s.usd(30), xrpIssue(), tiers));
        refuse(
            env,
            temMALFORMED,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({s.bob}),
            InDomain(uint256{1}));

        // An empty list, and a list of nine.
        refuse(
            env,
            temMALFORMED,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties(std::vector<Account>{}));
        std::vector<Account> nine;
        for (int i = 0; i < 9; ++i)
            nine.emplace_back("buyer" + std::to_string(i));
        refuse(
            env, temMALFORMED, create(s.alice, s.usd(30), xrpIssue(), tiers), Counterparties(nine));

        // An element that is a PriceTier: alone, and after a real entry. The
        // local checks refuse it at submission and Transactor::preflight1
        // refuses it in the engine, as for PriceTiers in testCreateTierCount.
        auto alone = create(s.alice, s.usd(30), xrpIssue(), tiers);
        alone[sfCounterparties] = arrayOf({priceTier(s.usd(1), XRP(10))});
        refuse(env, telENV_RPC_FAILED, alone);

        auto second = create(s.alice, s.usd(30), xrpIssue(), tiers);
        second[sfCounterparties] =
            arrayOf({counterpartyEntry(s.bob.human()), priceTier(s.usd(1), XRP(10))});
        refuse(env, telENV_RPC_FAILED, second);

        // The seller in its own list: alone, and after a real buyer.
        refuse(
            env,
            temMALFORMED,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({s.alice}));
        refuse(
            env,
            temMALFORMED,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({s.bob, s.alice}));

        // A buyer named twice: side by side, and apart.
        refuse(
            env,
            temMALFORMED,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({s.bob, s.bob}));
        refuse(
            env,
            temMALFORMED,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({s.bob, s.carol, s.bob}));

        // The zero account: alone, and after a real buyer.
        auto zero = create(s.alice, s.usd(30), xrpIssue(), tiers);
        zero[sfCounterparties] = arrayOf({counterpartyEntry(toBase58(xrpAccount()))});
        refuse(env, temINVALID_ACCOUNT_ID, zero);

        auto zeroSecond = create(s.alice, s.usd(30), xrpIssue(), tiers);
        zeroSecond[sfCounterparties] =
            arrayOf({counterpartyEntry(s.bob.human()), counterpartyEntry(toBase58(xrpAccount()))});
        refuse(env, temINVALID_ACCOUNT_ID, zeroSecond);

        // A zero DomainID.
        refuse(
            env, temMALFORMED, create(s.alice, s.usd(30), xrpIssue(), tiers), InDomain(uint256{}));
        env.close();

        expectFeesOnly(env, s.alice, before, 0);
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq)));
    }

    // Proves the limits are exactly 8: an offer with eight tiers and eight
    // counterparties is created, and the eighth buyer can buy at the eighth
    // tier.
    void
    testCreateLimits(FeatureBitset features)
    {
        testcase("Create accepts 8 tiers and 8 counterparties");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        std::vector<Account> buyers;
        for (int i = 0; i < 8; ++i)
            buyers.emplace_back("buyer" + std::to_string(i));
        for (auto const& buyer : buyers)
            env.fund(XRP(1'000), buyer);
        env.close();
        Account const last = buyers.back();
        env.trust(s.usd(100), last);
        env.close();

        // From 1 USD at 8 XRP each down to 8 USD at 1 XRP each.
        std::vector<Tier> tiers;
        for (int i = 1; i <= 8; ++i)
            tiers.push_back({s.usd(i), XRP(9 - i)});

        auto const before = stateOf(env, s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), tiers), Counterparties(buyers));
        env.close();
        auto const offer = keylet(s.alice, before.seq);

        {
            auto const sle = env.le(offer);
            if (!BEAST_EXPECT(sle))
                return;
            auto const storedTiers = sle->getFieldArray(sfPriceTiers).size();
            BEAST_EXPECTS(storedTiers == 8, std::to_string(storedTiers));
            if (!BEAST_EXPECT(sle->isFieldPresent(sfCounterparties)))
                return;
            auto const storedBuyers = sle->getFieldArray(sfCounterparties).size();
            BEAST_EXPECTS(storedBuyers == 8, std::to_string(storedBuyers));
        }
        expectAmount(env, offer, s.usd(30));
        env.require(Balance(s.alice, s.usd(970)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == before.owners + 1, std::to_string(env.ownerCount(s.alice)));

        // The eighth buyer takes 8 USD at the eighth tier: 8 x 1 XRP.
        XRPAmount const aliceXrp = xrpBalance(env, s.alice);
        XRPAmount const lastXrp = xrpBalance(env, last);
        env(accept(last, offer.key, s.usd(8)));
        env.close();
        env.require(Balance(last, s.usd(8)));
        expectAmount(env, offer, s.usd(22));
        BEAST_EXPECTS(
            xrpBalance(env, last) == lastXrp - XRP(8).value().xrp() - fee,
            to_string(xrpBalance(env, last)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceXrp + XRP(8).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
    }

    // Proves Expiration 0 is malformed, an Expiration the ledger has reached
    // costs a fee and creates nothing, and one second later is accepted.
    void
    testCreateExpiration(FeatureBitset features)
    {
        testcase("Create refuses a zero or past Expiration");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};
        std::vector<Tier> const tiers{{s.usd(1), XRP(10)}};
        auto const before = stateOf(env, s.alice);

        refuse(
            env,
            temBAD_EXPIRATION,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({s.bob}),
            Expires(NetClock::time_point{}));

        // Long past, and exactly the close time of the parent ledger.
        refuse(
            env,
            tecEXPIRED,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({s.bob}),
            Expires(NetClock::time_point{NetClock::duration{1}}));
        refuse(
            env,
            tecEXPIRED,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({s.bob}),
            Expires(env.current()->parentCloseTime()));
        env.close();

        // Two fees, and nothing created or locked.
        expectFeesOnly(env, s.alice, before, 2);
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq + 1)));

        // One second after the parent ledger closed is still in the future.
        NetClock::time_point const live = env.current()->parentCloseTime() + 1s;
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(30), xrpIssue(), tiers), Counterparties({s.bob}), Expires(live));
        env.close();

        auto const sle = env.le(keylet(s.alice, seq));
        if (!BEAST_EXPECT(sle))
            return;
        std::optional<std::uint32_t> const stored = sle->at(~sfExpiration);
        BEAST_EXPECTS(
            stored == live.time_since_epoch().count(), std::to_string(stored.value_or(0)));
        expectAmount(env, keylet(s.alice, seq), s.usd(30));
        env.require(Balance(s.alice, s.usd(970)));
    }

    // Proves every named counterparty must be an existing account.
    void
    testCreateNoTarget(FeatureBitset features)
    {
        testcase("Create refuses a counterparty that does not exist");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        Account const nobody{"nobody"};
        std::vector<Tier> const tiers{{s.usd(1), XRP(10)}};
        auto const before = stateOf(env, s.alice);

        // Alone, and after a buyer that does exist.
        refuse(
            env,
            tecNO_TARGET,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({nobody}));
        refuse(
            env,
            tecNO_TARGET,
            create(s.alice, s.usd(30), xrpIssue(), tiers),
            Counterparties({s.bob, nobody}));
        env.close();

        expectFeesOnly(env, s.alice, before, 2);
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq + 1)));
        BEAST_EXPECT(!env.le(keylet::account(nobody.id())));
    }

    // Proves an accept names exactly one non-zero ID, a bid is taken by its ID
    // alone, and a purchase needs a Quantity.
    void
    testAcceptIds(FeatureBitset features)
    {
        testcase("Accept refuses a bad combination of IDs and fields");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        Keylet const offer = makeOffer(env, s);
        Keylet const bid = makeBid(env, s, offer);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // Neither ID: nothing but the account, and a Quantity with no offer.
        auto bare = takeCounter(s.alice, bid.key);
        bare.removeMember(sfDirectedOfferCounterID.jsonName);
        refuse(env, temMALFORMED, bare);

        auto quantityOnly = accept(s.bob, offer.key, s.usd(2));
        quantityOnly.removeMember(sfDirectedOfferID.jsonName);
        refuse(env, temMALFORMED, quantityOnly);

        // Both IDs: as the buyer would buy, and as the seller would take.
        auto bothBuyer = accept(s.bob, offer.key, s.usd(2));
        bothBuyer[sfDirectedOfferCounterID] = to_string(bid.key);
        refuse(env, temMALFORMED, bothBuyer);

        auto bothSeller = takeCounter(s.alice, bid.key);
        bothSeller[sfDirectedOfferID] = to_string(offer.key);
        refuse(env, temMALFORMED, bothSeller);

        // A zero bid ID.
        refuse(env, temMALFORMED, takeCounter(s.alice, uint256{}));

        // A bid ID with a Quantity, and with a SendMax.
        auto withQuantity = takeCounter(s.alice, bid.key);
        withQuantity[sfQuantity] = toJson(s.usd(1));
        refuse(env, temMALFORMED, withQuantity);
        refuse(env, temMALFORMED, takeCounter(s.alice, bid.key), PayAtMost(XRP(5)));

        // A zero offer ID.
        refuse(env, temMALFORMED, accept(s.bob, uint256{}, s.usd(2)));

        // A purchase without a Quantity: bare, and with a SendMax.
        auto noQuantity = accept(s.bob, offer.key, s.usd(2));
        noQuantity.removeMember(sfQuantity.jsonName);
        refuse(env, temMALFORMED, noQuantity);
        refuse(env, temMALFORMED, noQuantity, PayAtMost(XRP(20)));
        env.close();

        // Neither party paid a fee; the offer and the bid are as they were.
        expectFeesOnly(env, s.alice, aliceBefore, 0);
        expectFeesOnly(env, s.bob, bobBefore, 0);
        expectAmount(env, offer, s.usd(10));
        expectAmount(env, bid, XRP(5));
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.alice, s.usd(990)));
    }

    // Proves a purchase needs a positive Quantity, and a SendMax must be
    // positive and in another asset than Quantity.
    void
    testAcceptAmounts(FeatureBitset features)
    {
        testcase("Accept refuses a bad Quantity or SendMax");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        Keylet const offer = makeOffer(env, s);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // Quantity zero or negative.
        refuse(env, temBAD_AMOUNT, accept(s.bob, offer.key, s.usd(0)));
        refuse(env, temBAD_AMOUNT, accept(s.bob, offer.key, s.usd(-2)));

        // SendMax zero or negative.
        refuse(env, temBAD_AMOUNT, accept(s.bob, offer.key, s.usd(2)), PayAtMost(XRP(0)));
        refuse(env, temBAD_AMOUNT, accept(s.bob, offer.key, s.usd(2)), PayAtMost(XRP(-20)));

        // SendMax in the asset being bought.
        refuse(env, temBAD_AMOUNT, accept(s.bob, offer.key, s.usd(2)), PayAtMost(s.usd(100)));

        // The same in XRP, which this offer does not sell: the two amounts
        // are compared before the offer is read.
        refuse(env, temBAD_AMOUNT, accept(s.bob, offer.key, XRP(2)), PayAtMost(XRP(20)));
        env.close();

        expectFeesOnly(env, s.alice, aliceBefore, 0);
        expectFeesOnly(env, s.bob, bobBefore, 0);
        expectAmount(env, offer, s.usd(10));
        env.require(Balance(s.bob, s.usd(0)));

        // The same purchase with a SendMax of exactly its price settles:
        // 2 x 10 XRP.
        env(accept(s.bob, offer.key, s.usd(2)), PayAtMost(XRP(20)));
        env.close();
        env.require(Balance(s.bob, s.usd(2)));
        expectAmount(env, offer, s.usd(8));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobBefore.xrp - XRP(20).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceBefore.xrp + XRP(20).value().xrp(),
            to_string(xrpBalance(env, s.alice)));
    }

    // Proves an accept of an ID that names no entry, or an entry of another
    // type, costs a fee and changes nothing.
    void
    testAcceptNoEntry(FeatureBitset features)
    {
        testcase("Accept refuses an ID that is missing or of another type");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        Keylet const offer = makeOffer(env, s);
        Keylet const bid = makeBid(env, s, offer);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // An ID nothing has.
        refuse(env, tecNO_ENTRY, accept(s.bob, uint256{1}, s.usd(2)));
        refuse(env, tecNO_ENTRY, takeCounter(s.alice, uint256{1}));

        // Each ID in the other's field.
        refuse(env, tecNO_ENTRY, accept(s.bob, bid.key, s.usd(2)));
        refuse(env, tecNO_ENTRY, takeCounter(s.alice, offer.key));

        // The ID of an account root.
        refuse(env, tecNO_ENTRY, accept(s.bob, keylet::account(s.alice.id()).key, s.usd(2)));
        refuse(env, tecNO_ENTRY, takeCounter(s.alice, keylet::account(s.bob.id()).key));
        env.close();

        // Three fees each; the offer and the bid are as they were.
        expectFeesOnly(env, s.alice, aliceBefore, 3);
        expectFeesOnly(env, s.bob, bobBefore, 3);
        expectAmount(env, offer, s.usd(10));
        expectAmount(env, bid, XRP(5));
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.alice, s.usd(990)));

        // Once the offer is cancelled its ID names nothing, and the bid
        // against it can no longer be taken.
        env(cancel(s.alice, offer.key));
        env.close();
        refuse(env, tecNO_ENTRY, accept(s.bob, offer.key, s.usd(2)));
        refuse(env, tecNO_ENTRY, takeCounter(s.alice, bid.key));
        env.close();

        BEAST_EXPECT(!env.le(offer));
        expectAmount(env, bid, XRP(5));
        env.require(Balance(s.alice, s.usd(1'000)));
        env.require(Balance(s.bob, s.usd(0)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceBefore.owners - 1,
            std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobBefore.owners, std::to_string(env.ownerCount(s.bob)));
    }

    // Proves a purchase is refused when its Quantity is in another asset, is
    // more than the offer has left, or is below the first tier, and is
    // malformed when its Quantity is in the reserved currency code.
    void
    testAcceptQuantity(FeatureBitset features)
    {
        testcase("Accept refuses a Quantity the offer cannot give");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        IOU const bad{s.gw, badCurrency()};
        Keylet const offer = makeOffer(env, s);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // In another asset: XRP, another IOU, and USD of another issuer.
        refuse(env, tecWRONG_ASSET, accept(s.bob, offer.key, XRP(2)));
        refuse(env, tecWRONG_ASSET, accept(s.bob, offer.key, s.eur(2)));
        refuse(env, tecWRONG_ASSET, accept(s.bob, offer.key, s.carol["USD"](2)));

        // In the reserved currency code: an accept's preflight holds its
        // Quantity to the rule a create and a bid hold their amounts to
        // (isValidDirectedOfferAmount), so this is malformed and costs
        // nothing.
        refuse(env, temBAD_AMOUNT, accept(s.bob, offer.key, bad(2)));

        // One more than the 10 USD the offer holds.
        refuse(env, tecINSUFFICIENT_FUNDS, accept(s.bob, offer.key, s.usd(11)));

        // Below the first tier's 2 USD.
        refuse(env, tecINSUFFICIENT_PAYMENT, accept(s.bob, offer.key, s.usd(1)));
        env.close();

        // Five fees for bob; nothing moved.
        expectFeesOnly(env, s.bob, bobBefore, 5);
        expectFeesOnly(env, s.alice, aliceBefore, 0);
        expectAmount(env, offer, s.usd(10));
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.alice, s.usd(990)));
    }

    // Proves a SendMax that is not in the offer's PaymentAsset is refused,
    // for an offer priced in XRP and for one priced in an IOU.
    void
    testAcceptSendMaxAsset(FeatureBitset features)
    {
        testcase("Accept refuses a SendMax in the wrong asset");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        // alice takes EUR, so that she can sell for it.
        env.trust(s.eur(100'000), s.alice);
        env.close();

        Keylet const forXrp = makeOffer(env, s);
        auto const seq = env.seq(s.alice);
        env(create(s.alice, s.usd(10), s.eur.issue(), {{s.usd(2), s.eur(3)}}),
            Counterparties({s.bob}));
        env.close();
        Keylet const forEur = keylet(s.alice, seq);

        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // Priced in XRP: a SendMax in an IOU, and in USD of another issuer,
        // which is not the asset being bought either.
        refuse(env, tecWRONG_ASSET, accept(s.bob, forXrp.key, s.usd(2)), PayAtMost(s.eur(100)));
        refuse(
            env,
            tecWRONG_ASSET,
            accept(s.bob, forXrp.key, s.usd(2)),
            PayAtMost(s.carol["USD"](100)));

        // Priced in EUR: a SendMax in XRP, and in EUR of another issuer.
        refuse(env, tecWRONG_ASSET, accept(s.bob, forEur.key, s.usd(2)), PayAtMost(XRP(1'000)));
        refuse(
            env,
            tecWRONG_ASSET,
            accept(s.bob, forEur.key, s.usd(2)),
            PayAtMost(s.carol["EUR"](100)));
        env.close();

        // Four fees for bob; both offers are whole.
        expectFeesOnly(env, s.bob, bobBefore, 4);
        expectFeesOnly(env, s.alice, aliceBefore, 0);
        expectAmount(env, forXrp, s.usd(10));
        expectAmount(env, forEur, s.usd(10));
        env.require(Balance(s.bob, s.usd(0)));
        env.require(Balance(s.alice, s.usd(980)));
    }

    // Proves a cancel names exactly one non-zero ID.
    void
    testCancelMalformed(FeatureBitset features)
    {
        testcase("Cancel refuses both, neither or a zero ID");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        Keylet const offer = makeOffer(env, s);
        Keylet const bid = makeBid(env, s, offer);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // Both IDs, from the seller and from the buyer.
        auto bothSeller = cancel(s.alice, offer.key);
        bothSeller[sfDirectedOfferCounterID] = to_string(bid.key);
        refuse(env, temMALFORMED, bothSeller);

        auto bothBuyer = cancelCounter(s.bob, bid.key);
        bothBuyer[sfDirectedOfferID] = to_string(offer.key);
        refuse(env, temMALFORMED, bothBuyer);

        // Neither ID.
        auto neither = cancel(s.alice, offer.key);
        neither.removeMember(sfDirectedOfferID.jsonName);
        refuse(env, temMALFORMED, neither);

        // A zero offer ID, and a zero bid ID.
        refuse(env, temMALFORMED, cancel(s.alice, uint256{}));
        refuse(env, temMALFORMED, cancelCounter(s.bob, uint256{}));
        env.close();

        expectFeesOnly(env, s.alice, aliceBefore, 0);
        expectFeesOnly(env, s.bob, bobBefore, 0);
        expectAmount(env, offer, s.usd(10));
        expectAmount(env, bid, XRP(5));
        env.require(Balance(s.alice, s.usd(990)));
    }

    // Proves a cancel of an ID that names no entry, or an entry of another
    // type, costs a fee and changes nothing, and that an entry can be
    // cancelled only once.
    void
    testCancelNoEntry(FeatureBitset features)
    {
        testcase("Cancel refuses an ID that is missing or of another type");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        Keylet const offer = makeOffer(env, s);
        Keylet const bid = makeBid(env, s, offer);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // An ID nothing has.
        refuse(env, tecNO_ENTRY, cancel(s.alice, uint256{1}));
        refuse(env, tecNO_ENTRY, cancelCounter(s.bob, uint256{1}));

        // Each ID in the other's field, from each party.
        refuse(env, tecNO_ENTRY, cancel(s.alice, bid.key));
        refuse(env, tecNO_ENTRY, cancel(s.bob, bid.key));
        refuse(env, tecNO_ENTRY, cancelCounter(s.alice, offer.key));
        refuse(env, tecNO_ENTRY, cancelCounter(s.bob, offer.key));

        // The ID of an account root.
        refuse(env, tecNO_ENTRY, cancel(s.alice, keylet::account(s.alice.id()).key));
        refuse(env, tecNO_ENTRY, cancelCounter(s.bob, keylet::account(s.bob.id()).key));
        env.close();

        // Four fees each; the offer and the bid are as they were.
        expectFeesOnly(env, s.alice, aliceBefore, 4);
        expectFeesOnly(env, s.bob, bobBefore, 4);
        expectAmount(env, offer, s.usd(10));
        expectAmount(env, bid, XRP(5));
        env.require(Balance(s.alice, s.usd(990)));

        // Each is cancelled once; a second cancel finds nothing.
        env(cancel(s.alice, offer.key));
        env(cancelCounter(s.bob, bid.key));
        env.close();
        refuse(env, tecNO_ENTRY, cancel(s.alice, offer.key));
        refuse(env, tecNO_ENTRY, cancelCounter(s.bob, bid.key));
        env.close();

        BEAST_EXPECT(!env.le(offer));
        BEAST_EXPECT(!env.le(bid));
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECTS(
            env.ownerCount(s.alice) == aliceBefore.owners - 1,
            std::to_string(env.ownerCount(s.alice)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobBefore.owners - 1, std::to_string(env.ownerCount(s.bob)));

        // Six fees each in all, and bob has his 5 XRP back.
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceBefore.xrp - XRPAmount{fee.drops() * 6},
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) ==
                bobBefore.xrp + XRP(5).value().xrp() - XRPAmount{fee.drops() * 6},
            to_string(xrpBalance(env, s.bob)));
    }

    // Proves a bid needs a non-zero offer ID, a positive Quantity and Amount
    // in real currencies and in different assets, and a non-zero Expiration.
    void
    testCounterMalformed(FeatureBitset features)
    {
        testcase("CounterCreate refuses bad IDs, amounts and Expiration");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        IOU const bad{s.gw, badCurrency()};
        Keylet const offer = makeOffer(env, s);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // A zero offer ID.
        refuse(env, temMALFORMED, counter(s.bob, uint256{}, s.usd(5), XRP(30)));

        // Quantity zero or negative.
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, s.usd(0), XRP(30)));
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, s.usd(-5), XRP(30)));

        // Amount zero or negative.
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, s.usd(5), XRP(0)));
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, s.usd(5), XRP(-30)));

        // Quantity or Amount in the reserved currency code.
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, bad(5), XRP(30)));
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, s.usd(5), bad(30)));

        // Both in one asset: XRP, and the IOU.
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, XRP(5), XRP(30)));
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, s.usd(5), s.usd(30)));

        // Expiration 0.
        refuse(
            env,
            temBAD_EXPIRATION,
            counter(s.bob, offer.key, s.usd(5), XRP(30)),
            Expires(NetClock::time_point{}));
        env.close();

        // No fee, no bid, nothing locked.
        expectFeesOnly(env, s.bob, bobBefore, 0);
        expectFeesOnly(env, s.alice, aliceBefore, 0);
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, bobBefore.seq)));
        expectAmount(env, offer, s.usd(10));

        // The bid they were all built from is accepted.
        env(counter(s.bob, offer.key, s.usd(5), XRP(30)));
        env.close();
        auto const sle = env.le(counterKeylet(s.bob, bobBefore.seq));
        if (!BEAST_EXPECT(sle))
            return;
        STAmount const quantity = sle->at(sfQuantity);
        BEAST_EXPECTS(quantity == s.usd(5).value(), quantity.getFullText());
        AccountID const destination = sle->at(sfDestination);
        BEAST_EXPECTS(destination == s.alice.id(), toBase58(destination));
        uint256 const against = sle->at(sfDirectedOfferID);
        BEAST_EXPECTS(against == offer.key, to_string(against));
        expectAmount(env, counterKeylet(s.bob, bobBefore.seq), XRP(30));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobBefore.xrp - XRP(30).value().xrp() - fee,
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobBefore.owners + 1, std::to_string(env.ownerCount(s.bob)));
    }

    // Proves a bid against an ID that names no offer, or with an Expiration
    // the ledger has reached, costs a fee and locks nothing.
    void
    testCounterRefused(FeatureBitset features)
    {
        testcase("CounterCreate refuses a missing offer and a past Expiration");
        using namespace jtx;
        using namespace directed_offer;
        using namespace std::chrono_literals;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        Keylet const offer = makeOffer(env, s);
        Keylet const bid = makeBid(env, s, offer);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // An ID nothing has, the ID of an account root, and the ID of a bid.
        refuse(env, tecNO_ENTRY, counter(s.bob, uint256{1}, s.usd(1), XRP(7)));
        refuse(
            env, tecNO_ENTRY, counter(s.bob, keylet::account(s.alice.id()).key, s.usd(1), XRP(7)));
        refuse(env, tecNO_ENTRY, counter(s.bob, bid.key, s.usd(1), XRP(7)));

        // An Expiration long past, and exactly the close time of the parent
        // ledger.
        refuse(
            env,
            tecEXPIRED,
            counter(s.bob, offer.key, s.usd(1), XRP(7)),
            Expires(NetClock::time_point{NetClock::duration{1}}));
        refuse(
            env,
            tecEXPIRED,
            counter(s.bob, offer.key, s.usd(1), XRP(7)),
            Expires(env.current()->parentCloseTime()));
        env.close();

        // Five fees for bob; no new bid, and nothing more locked.
        expectFeesOnly(env, s.bob, bobBefore, 5);
        expectFeesOnly(env, s.alice, aliceBefore, 0);
        for (std::uint32_t i = 0; i < 5; ++i)
            BEAST_EXPECTS(!env.le(counterKeylet(s.bob, bobBefore.seq + i)), std::to_string(i));
        expectAmount(env, offer, s.usd(10));
        expectAmount(env, bid, XRP(5));

        // One second after the parent ledger closed is still in the future.
        NetClock::time_point const live = env.current()->parentCloseTime() + 1s;
        auto const seq = env.seq(s.bob);
        env(counter(s.bob, offer.key, s.usd(1), XRP(7)), Expires(live));
        env.close();

        auto const sle = env.le(counterKeylet(s.bob, seq));
        if (!BEAST_EXPECT(sle))
            return;
        std::optional<std::uint32_t> const stored = sle->at(~sfExpiration);
        BEAST_EXPECTS(
            stored == live.time_since_epoch().count(), std::to_string(stored.value_or(0)));
        expectAmount(env, counterKeylet(s.bob, seq), XRP(7));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) ==
                bobBefore.xrp - XRP(7).value().xrp() - XRPAmount{fee.drops() * 6},
            to_string(xrpBalance(env, s.bob)));
    }

    // Proves none of the four transactions takes a flag of its own.
    void
    testInvalidFlags(FeatureBitset features)
    {
        testcase("All four transactions refuse a flag that is not universal");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;
        Keylet const offer = makeOffer(env, s);
        Keylet const bid = makeBid(env, s, offer);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // Each transaction is acceptable but for the flag.
        for (std::uint32_t const flag : {0x0000'0001u, 0x0001'0000u})
        {
            refuse(
                env,
                temINVALID_FLAG,
                create(s.alice, s.usd(10), xrpIssue(), {{s.usd(2), XRP(10)}}),
                Counterparties({s.bob}),
                Txflags(flag));
            refuse(env, temINVALID_FLAG, accept(s.bob, offer.key, s.usd(2)), Txflags(flag));
            refuse(env, temINVALID_FLAG, takeCounter(s.alice, bid.key), Txflags(flag));
            refuse(env, temINVALID_FLAG, cancel(s.alice, offer.key), Txflags(flag));
            refuse(env, temINVALID_FLAG, cancelCounter(s.bob, bid.key), Txflags(flag));
            refuse(
                env, temINVALID_FLAG, counter(s.bob, offer.key, s.usd(1), XRP(7)), Txflags(flag));
        }
        env.close();

        expectFeesOnly(env, s.alice, aliceBefore, 0);
        expectFeesOnly(env, s.bob, bobBefore, 0);
        expectAmount(env, offer, s.usd(10));
        expectAmount(env, bid, XRP(5));
        env.require(Balance(s.alice, s.usd(990)));
        env.require(Balance(s.bob, s.usd(0)));

        // Without the flag the seller takes the bid: 1 USD for 5 XRP.
        env(takeCounter(s.alice, bid.key));
        env.close();
        BEAST_EXPECT(!env.le(bid));
        expectAmount(env, offer, s.usd(9));
        env.require(Balance(s.bob, s.usd(1)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceBefore.xrp + XRP(5).value().xrp() - fee,
            to_string(xrpBalance(env, s.alice)));
        BEAST_EXPECTS(
            env.ownerCount(s.bob) == bobBefore.owners - 1, std::to_string(env.ownerCount(s.bob)));
    }

    // Proves the amount checks hold when the sold asset or the payment asset
    // is an MPT: nothing to sell, an MPT traded for itself, a tier in another
    // issuance, a price above the largest MPT amount, and a Quantity the
    // offer cannot give.
    void
    testMptAmounts(FeatureBitset features)
    {
        testcase("The amount checks apply to an MPT");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        XRPAmount const fee = env.current()->fees().base;

        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mptGw.create({.ownerCount = 1, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        env.close();
        auto const mpt = mptGw["MPT"];
        MPTIssue const mptIssue{mpt.issuanceID};
        // One unit of an issuance that does not exist: none of these checks
        // reads the issuance.
        STAmount const other{MPTIssue{makeMptID(1, s.alice.id())}, 1};
        env(pay(s.gw, s.alice, mpt(1'000)));
        env(pay(s.gw, s.bob, s.usd(1'000)));
        env.close();

        // alice offers bob 100 MPT at 1 USD each, two or more at a time.
        auto const seq = env.seq(s.alice);
        env(create(s.alice, mpt(100), s.usd.issue(), {{mpt(2), s.usd(1)}}),
            Counterparties({s.bob}));
        env.close();
        Keylet const offer = keylet(s.alice, seq);
        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // Create: nothing to sell, and an MPT paid for in itself.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, mpt(0), s.usd.issue(), {{mpt(1), s.usd(1)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, mpt(100), mptIssue, {{mpt(1), mpt(1)}}),
            Counterparties({s.bob}));

        // MinQuantity in another issuance, zero, and above Amount.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, mpt(100), s.usd.issue(), {{other, s.usd(1)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, mpt(100), s.usd.issue(), {{mpt(0), s.usd(1)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, mpt(100), s.usd.issue(), {{mpt(101), s.usd(1)}}),
            Counterparties({s.bob}));

        // USD paid for in the MPT: a UnitPrice in another issuance, of zero,
        // and one at which the whole Amount costs more than the largest MPT
        // amount: 30 x 4 x 10^17, against a maximum near 9.2 x 10^18.
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), mptIssue, {{s.usd(1), other}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), mptIssue, {{s.usd(1), mpt(0)}}),
            Counterparties({s.bob}));
        refuse(
            env,
            temBAD_AMOUNT,
            create(s.alice, s.usd(30), mptIssue, {{s.usd(1), mpt(400'000'000'000'000'000)}}),
            Counterparties({s.bob}));

        // Accept: no Quantity, and a SendMax in the MPT being bought.
        refuse(env, temBAD_AMOUNT, accept(s.bob, offer.key, mpt(0)));
        refuse(env, temBAD_AMOUNT, accept(s.bob, offer.key, mpt(2)), PayAtMost(mpt(5)));

        // CounterCreate: no Quantity, no Amount, and both in the MPT.
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, mpt(0), s.usd(1)));
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, s.usd(1), mpt(0)));
        refuse(env, temBAD_AMOUNT, counter(s.bob, offer.key, mpt(1), mpt(1)));
        env.close();

        // No fee, no entry, nothing locked or paid.
        expectFeesOnly(env, s.alice, aliceBefore, 0);
        expectFeesOnly(env, s.bob, bobBefore, 0);
        BEAST_EXPECT(!env.le(keylet(s.alice, aliceBefore.seq)));
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, bobBefore.seq)));
        expectAmount(env, offer, mpt(100));

        // A purchase in another issuance, of one more than the 100 MPT the
        // offer holds, below the first tier's 2 MPT, and with a SendMax in
        // another issuance than the USD it is priced in.
        refuse(env, tecWRONG_ASSET, accept(s.bob, offer.key, other));
        refuse(env, tecINSUFFICIENT_FUNDS, accept(s.bob, offer.key, mpt(101)));
        refuse(env, tecINSUFFICIENT_PAYMENT, accept(s.bob, offer.key, mpt(1)));
        refuse(env, tecWRONG_ASSET, accept(s.bob, offer.key, mpt(2)), PayAtMost(other));
        env.close();

        // Four fees for bob; nothing moved.
        expectFeesOnly(env, s.bob, bobBefore, 4);
        expectFeesOnly(env, s.alice, aliceBefore, 0);
        expectAmount(env, offer, mpt(100));
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 900, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 0, std::to_string(mptGw.getBalance(s.bob)));
        env.require(Balance(s.alice, s.usd(1'000)));
        env.require(Balance(s.bob, s.usd(1'000)));

        // The smallest purchase settles with a SendMax of exactly its price:
        // 2 MPT for 2 USD.
        env(accept(s.bob, offer.key, mpt(2)), PayAtMost(s.usd(2)));
        env.close();
        expectAmount(env, offer, mpt(98));
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 900, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 2, std::to_string(mptGw.getBalance(s.bob)));
        env.require(Balance(s.alice, s.usd(1'002)));
        env.require(Balance(s.bob, s.usd(998)));
        BEAST_EXPECTS(
            xrpBalance(env, s.bob) == bobBefore.xrp - XRPAmount{fee.drops() * 5},
            to_string(xrpBalance(env, s.bob)));
        BEAST_EXPECTS(
            xrpBalance(env, s.alice) == aliceBefore.xrp, to_string(xrpBalance(env, s.alice)));
    }

    // Proves an MPT amount above the protocol maximum never reaches a
    // DirectedOffer transactor, in any amount the buyer or the seller sets.
    // With every amendment on it is malformed: the check every transaction
    // gets (Transactor::preflightUniversal, under fixCleanup3_2_0) refuses it,
    // and the transactors' own check, isValidDirectedOfferAmount, would too
    // (tested directly in src/tests/libxrpl/ledger/DirectedOfferHelpers.cpp).
    // Once fixCleanup3_2_0 is off that first check is gone, and so is the
    // gate DirectedOffer keeps on that amendment: the same four transactions
    // are temDISABLED. Either way none takes a fee or a sequence.
    void
    testMptAboveMaximum(FeatureBitset features, bool withCleanup)
    {
        testcase(
            std::string{"An MPT amount above the maximum is "} +
            (withCleanup ? "malformed" : "disabled without fixCleanup3_2_0"));
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};

        MPTTester mptGw(env, s.gw, {.holders = {s.alice, s.bob}, .fund = false});
        mptGw.create({.ownerCount = 1, .flags = tfMPTCanEscrow | tfMPTCanTransfer | tfMPTCanTrade});
        mptGw.authorize({.account = s.alice});
        mptGw.authorize({.account = s.bob});
        env.close();
        auto const mpt = mptGw["MPT"];
        MPTIssue const mptIssue{mpt.issuanceID};
        // An issuance that does not exist: preflight does not read the ledger.
        MPTIssue const otherIssue{makeMptID(1, s.alice.id())};
        env(pay(s.gw, s.alice, mpt(1'000)));
        env(pay(s.gw, s.bob, s.usd(1'000)));
        env.close();

        // alice offers bob 100 MPT at 1 USD each.
        auto const seq = env.seq(s.alice);
        env(create(s.alice, mpt(100), s.usd.issue(), {{mpt(1), s.usd(1)}}),
            Counterparties({s.bob}));
        env.close();
        Keylet const offer = keylet(s.alice, seq);

        if (!withCleanup)
        {
            env.disableFeature(fixCleanup3_2_0);
            env.close();
        }
        BEAST_EXPECT(env.enabled(fixCleanup3_2_0) == withCleanup);
        BEAST_EXPECT(env.enabled(featureDirectedOffer));
        TER const expected = withCleanup ? TER{temBAD_AMOUNT} : TER{temDISABLED};

        auto const aliceBefore = stateOf(env, s.alice);
        auto const bobBefore = stateOf(env, s.bob);

        // The Amount of a create.
        refuseRebuilt(
            env,
            expected,
            env.jt(
                create(s.alice, mpt(100), s.usd.issue(), {{mpt(1), s.usd(1)}}),
                Counterparties({s.bob})),
            s.alice,
            [&mptIssue](STObject& tx) {
                tx.setFieldAmount(sfAmount, aboveMaximum(sfAmount, mptIssue));
            });

        // The Quantity of a purchase.
        refuseRebuilt(
            env,
            expected,
            env.jt(accept(s.bob, offer.key, mpt(1))),
            s.bob,
            [&mptIssue](STObject& tx) {
                tx.setFieldAmount(sfQuantity, aboveMaximum(sfQuantity, mptIssue));
            });

        // The Quantity of a bid.
        refuseRebuilt(
            env,
            expected,
            env.jt(counter(s.bob, offer.key, mpt(1), s.usd(1))),
            s.bob,
            [&mptIssue](STObject& tx) {
                tx.setFieldAmount(sfQuantity, aboveMaximum(sfQuantity, mptIssue));
            });

        // The Amount of a bid, in another MPT than its Quantity.
        refuseRebuilt(
            env,
            expected,
            env.jt(counter(s.bob, offer.key, mpt(1), s.usd(1))),
            s.bob,
            [&otherIssue](STObject& tx) {
                tx.setFieldAmount(sfAmount, aboveMaximum(sfAmount, otherIssue));
            });
        env.close();

        // No offer or bid was created, nothing more is locked or paid, and
        // no refusal took a fee or a sequence.
        expectFeesOnly(env, s.alice, aliceBefore, 0);
        expectFeesOnly(env, s.bob, bobBefore, 0);
        BEAST_EXPECT(!env.le(keylet(s.alice, aliceBefore.seq)));
        BEAST_EXPECT(!env.le(counterKeylet(s.bob, bobBefore.seq)));
        expectAmount(env, offer, mpt(100));
        BEAST_EXPECTS(mptGw.getBalance(s.alice) == 900, std::to_string(mptGw.getBalance(s.alice)));
        BEAST_EXPECTS(mptGw.getBalance(s.bob) == 0, std::to_string(mptGw.getBalance(s.bob)));
        env.require(Balance(s.bob, s.usd(1'000)));
    }

    // Pins the result that binds consensus for an array element that is not
    // the object its array declares. A submitted transaction never gets that
    // far: the local checks refuse it, as testCreateTierCount and
    // testCreateBuyers show. One that reaches the engine another way, from a
    // peer or in a proposed ledger, is refused by Transactor::preflight1
    // with temMALFORMED, before DirectedOfferCreate::preflight reads the
    // elements. That check is gated on fixCleanup3_5_0, and
    // DirectedOfferCreate needs none of its own: without the amendment the
    // transaction is disabled.
    void
    testArrayElementsInEngine(FeatureBitset features)
    {
        testcase("The engine refuses an array element of another type");
        using namespace jtx;
        using namespace directed_offer;

        Env env{*this, features};
        Setup const s{env};
        auto const before = stateOf(env, s.alice);
        std::vector<Tier> const tiers{{s.usd(1), XRP(10)}};

        // A SignerEntry, which like a CounterpartyEntry has an Account.
        json::Value signerEntry;
        signerEntry[sfSignerEntry][sfAccount] = s.bob.human();
        signerEntry[sfSignerEntry][sfSignerWeight] = 1;

        struct Case
        {
            std::string name;
            json::Value tx;
            // What the local checks say of it; empty if they pass it.
            std::string localReason;
        };
        std::vector<Case> cases;

        // The control: one PriceTier and one CounterpartyEntry.
        auto const wellFormed = [&] {
            auto jv = create(s.alice, s.usd(30), xrpIssue(), tiers);
            jv[sfCounterparties] = arrayOf({counterpartyEntry(s.bob.human())});
            return jv;
        };
        cases.push_back({"well formed", wellFormed(), ""});
        {
            auto jv = wellFormed();
            jv[sfPriceTiers] = arrayOf({counterpartyEntry(s.carol.human())});
            cases.push_back(
                {"PriceTiers holds a CounterpartyEntry",
                 jv,
                 "PriceTiers element is CounterpartyEntry."});
        }
        {
            auto jv = wellFormed();
            jv[sfPriceTiers].append(counterpartyEntry(s.carol.human()));
            cases.push_back(
                {"PriceTiers holds a PriceTier and a CounterpartyEntry",
                 jv,
                 "PriceTiers element is CounterpartyEntry."});
        }
        {
            auto jv = wellFormed();
            jv[sfCounterparties] = arrayOf({priceTier(s.usd(1), XRP(10))});
            cases.push_back(
                {"Counterparties holds a PriceTier", jv, "Counterparties element is PriceTier."});
        }
        {
            auto jv = wellFormed();
            jv[sfCounterparties].append(priceTier(s.usd(1), XRP(10)));
            cases.push_back(
                {"Counterparties holds a CounterpartyEntry and a PriceTier",
                 jv,
                 "Counterparties element is PriceTier."});
        }
        {
            auto jv = wellFormed();
            jv[sfCounterparties] = arrayOf({signerEntry});
            cases.push_back(
                {"Counterparties holds a SignerEntry",
                 jv,
                 "Counterparties element is SignerEntry."});
        }

        // Each transaction is built and signed, and never submitted.
        std::vector<JTx> built;
        for (auto const& test : cases)
        {
            bool const malformed = !test.localReason.empty();
            auto jt = env.jt(test.tx);
            if (!BEAST_EXPECTS(jt.stx != nullptr, test.name + ": could not be built"))
                return;

            // The local checks, which stop a submission.
            std::string reason;
            bool const passesLocal = passesLocalChecks(*jt.stx, reason);
            BEAST_EXPECTS(passesLocal == !malformed, test.name + ": local checks");
            BEAST_EXPECTS(reason == test.localReason, test.name + ": " + reason);

            // The engine's preflight, which every validator runs.
            TER const expected = malformed ? TER{temMALFORMED} : TER{tesSUCCESS};
            auto const preflighted =
                preflight(env.app(), env.current()->rules(), *jt.stx, TapNone, env.journal);
            BEAST_EXPECTS(
                preflighted.ter == expected,
                test.name + ": preflight " + transToken(preflighted.ter));

            // The whole engine, on a copy of the open ledger: a tem result
            // is not applied, so it takes no fee and no sequence.
            OpenView view(&*env.current());
            auto const applied = xrpl::apply(env.app(), view, *jt.stx, TapNone, env.journal);
            BEAST_EXPECTS(
                applied.ter == expected, test.name + ": apply " + transToken(applied.ter));
            BEAST_EXPECTS(applied.applied == !malformed, test.name + ": applied");
            auto const offer = view.read(keylet(s.alice, before.seq));
            BEAST_EXPECTS(static_cast<bool>(offer) == !malformed, test.name + ": offer");
            auto const sleAlice = view.read(keylet::account(s.alice.id()));
            if (!BEAST_EXPECT(sleAlice))
                return;
            BEAST_EXPECTS(
                sleAlice->at(sfSequence) == before.seq + (malformed ? 0u : 1u),
                test.name + ": sequence " + std::to_string(sleAlice->at(sfSequence)));

            built.push_back(std::move(jt));
        }

        // Nothing was submitted, so the ledger is as it was.
        env.close();
        expectFeesOnly(env, s.alice, before, 0);
        env.require(Balance(s.alice, s.usd(1'000)));
        BEAST_EXPECT(!env.le(keylet(s.alice, before.seq)));

        // Without fixCleanup3_5_0 the engine's element check is off, and so
        // is the transaction: no ledger relies on a check in the transactor.
        env.disableFeature(fixCleanup3_5_0);
        env.close();
        BEAST_EXPECT(!env.enabled(fixCleanup3_5_0));
        BEAST_EXPECT(env.enabled(featureDirectedOffer));
        for (std::size_t i = 0; i < built.size(); ++i)
        {
            auto const preflighted =
                preflight(env.app(), env.current()->rules(), *built[i].stx, TapNone, env.journal);
            BEAST_EXPECTS(
                preflighted.ter == temDISABLED,
                cases[i].name + ": preflight without fixCleanup3_5_0 " +
                    transToken(preflighted.ter));
        }
    }

    void
    testWithFeats(FeatureBitset features)
    {
        testCreateAmount(features);
        testCreateTierCount(features);
        testCreateTierAmounts(features);
        testCreateTierOrder(features);
        testCreateBuyers(features);
        testCreateLimits(features);
        testCreateExpiration(features);
        testCreateNoTarget(features);
        testAcceptIds(features);
        testAcceptAmounts(features);
        testAcceptNoEntry(features);
        testAcceptQuantity(features);
        testAcceptSendMaxAsset(features);
        testCancelMalformed(features);
        testCancelNoEntry(features);
        testCounterMalformed(features);
        testCounterRefused(features);
        testInvalidFlags(features);
        testMptAmounts(features);
        testMptAboveMaximum(features, true);
        testMptAboveMaximum(features, false);
        testArrayElementsInEngine(features);
    }

public:
    void
    run() override
    {
        using namespace jtx;
        auto const all = testableAmendments();
        testWithFeats(all);
    }
};

BEAST_DEFINE_TESTSUITE(DirectedOfferMalformed, app, xrpl);

}  // namespace xrpl::test
