#include "economy.hpp"
#include "economy_government.hpp"
#include "economy_stats.hpp"
#include "economy_production.hpp"
#include "economy_trade_routes.hpp"
#include "construction.hpp"
#include "demographics.hpp"
#include "demographics_templates.hpp"
#include "dcon_generated.hpp"
#include "ai_economy.hpp"
#include "system_state.hpp"
#include "prng.hpp"
#include "province_templates.hpp"
#include "triggers.hpp"
#include "advanced_province_buildings.hpp"
#include "price.hpp"
#include "economy_pops.hpp"
#include "commodities.hpp"
#include "province.hpp"
#include "money.hpp"
#include "economy_constants.hpp"
#include "economy_factory_view.hpp"
#include "events.hpp"
#include "commands.hpp"
#include <vector>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <limits>
#include <cmath>
#include "economy_pops_constants.hpp"
#include "economy_templates.hpp"
#include "economy_templates_pure.hpp"
#include "military_templates.hpp"
#include "nations_templates.hpp"
#include "national_budget.hpp"

namespace economy {

double factory_input_escrow_total();

// LOCAL EXPERIMENT: set by daily_update() so diagnostic code can distinguish presimulation
// from normal play without changing the update signature.
static bool presimulation_update_active = false;

bool is_presimulation_update() {
	return presimulation_update_active;
}

// LOCAL EXPERIMENT (ALICE_EXP_REFUND_PAID_ONLY=1): the consumption stage debits pops only for what
// they actually spent, but the satisfaction stage refunds "required minus spent" -- money that was
// never debited. Refund only the paid-but-undelivered part: paid_ratio * (1 - bought_ratio).
static bool const refund_paid_only = []() {
	auto e = std::getenv("ALICE_EXP_REFUND_PAID_ONLY");
	// LOCAL DEFAULT (landing branch): on unless explicitly disabled. 90-year gate passed.
	return e ? std::atoi(e) != 0 : true;
}();
// LOCAL EXPERIMENT (ALICE_EXP_REFUND_FROM_ESCROW=1): pay pop refunds by transferring money back
// from the market's money pool (where the consumption payment went) instead of creating it.
// REJECTED: the payment is already distributed to producers at settlement, so this drives the
// market money pool negative (ESC2_1234: market -355M, total M -333M, GDP -13pct, factory -68pct).
// Kept default-off as a diagnostic; the correct long-term fix is on the producer-payout side.
static bool const refund_from_escrow = []() {
	auto e = std::getenv("ALICE_EXP_REFUND_FROM_ESCROW");
	return e && std::atoi(e) != 0;
}();
static bool const refund_zeroed = refund_paid_only && !refund_from_escrow;
// LOCAL EXPERIMENT (ALICE_EXP_HOUSEHOLD_CLEARING=1): settle household goods after the same day's
// market clear. The escrow is the goods spending already deducted from pop savings; producers are
// paid only the actual cleared household value and the residual returns to the same households.
// Default 0 keeps upstream behaviour.
static bool const household_clearing = []() {
	auto e = std::getenv("ALICE_EXP_HOUSEHOLD_CLEARING");
	return e && std::atoi(e) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_HOUSEHOLD_BATCH_SETTLEMENT=1): when household clearing is on,
// pay each commodity's household purchase against the registered seller supply batches instead
// of the market-level production-share reconstruction. Requires ALICE_EXP_HOUSEHOLD_CLEARING=1.
// Default 0 keeps the existing household clearing path.
static bool const household_batch_settlement = []() {
	auto e = std::getenv("ALICE_EXP_HOUSEHOLD_BATCH_SETTLEMENT");
	return household_clearing && e && std::atoi(e) != 0;
}();
bool household_batch_settlement_enabled() {
	return household_batch_settlement;
}
// LOCAL EXPERIMENT (ALICE_EXP_FACTORY_INPUT_SETTLEMENT=1): factories already deduct input
// costs from profit. Hold that deducted value in a province/commodity escrow and pay the
// actual seller batches at the next market clear; refund any unused input budget to the
// factory bank. Default 0 keeps upstream behaviour.
static bool const factory_input_settlement = []() {
	auto e = std::getenv("ALICE_EXP_FACTORY_INPUT_SETTLEMENT");
	return e && std::atoi(e) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_CLEARING_CREDIT=1): when household clearing is on, fund the
// domestic buyer side of the actual cleared value with an explicit bank clearing credit. The
// credit is a liability, not market income: the bank account is debited and the amount is traced
// for later government/producer repayment. Default 0 keeps the household-only settlement.
static bool const clearing_credit = []() {
	auto e = std::getenv("ALICE_EXP_CLEARING_CREDIT");
	return e && std::atoi(e) != 0;
}();


// LOCAL EXPERIMENT (ALICE_EXP_SPOILAGE=1): replace the engine's global stockpile decay constant
// (1/3650 per day, about 9.5pct per year) with ALICE_SPOILAGE_ANNUAL. The mod main data has no
// per-commodity spoilage field, so this is the single lever to test storage-loss levels.
static bool const spoilage_override = []() {
	auto e = std::getenv("ALICE_EXP_SPOILAGE");
	return e && std::atoi(e) != 0;
}();
static float const spoilage_annual = []() {
	auto e = std::getenv("ALICE_SPOILAGE_ANNUAL");
	return e ? std::clamp(float(std::atof(e)), 0.f, 1.f) : 0.01f;
}();
static float daily_spoilage() {
	return spoilage_override ? (spoilage_annual / 365.f) : stockpile_spoilage;
}


// LOCAL EXPERIMENT (ALICE_EXP_NEEDS_SCALE=1): multiply every life/everyday/luxury need quantity by
// ALICE_NEEDS_SCALE_FACTOR. Used to test whether the need/production/price calibration is the
// binding constraint. Default off = factor 1.
static bool const needs_scale_enabled = []() {
	auto e = std::getenv("ALICE_EXP_NEEDS_SCALE");
	return e && std::atoi(e) != 0;
}();
static float const needs_scale_factor = []() {
	auto e = std::getenv("ALICE_NEEDS_SCALE_FACTOR");
	return e ? std::clamp(float(std::atof(e)), 0.0001f, 100.f) : 0.01f;
}();

// LOCAL EXPERIMENT (ALICE_EXP_FOOD_RELIEF=1): when grain stock exceeds a target number of days,
// the state buys the excess from the market (treasury -> market money, conserved) and distributes
// it free to pops as subsistence, raising their free life-needs ratio. Default off.
static bool const food_relief = []() {
	auto e = std::getenv("ALICE_EXP_FOOD_RELIEF");
	return e && std::atoi(e) != 0;
}();
static float const food_relief_share = []() {
	auto e = std::getenv("ALICE_FOOD_RELIEF_SHARE");
	return e ? std::clamp(float(std::atof(e)), 0.f, 1.f) : 0.8f;
}();
static float const food_relief_target_days = []() {
	auto e = std::getenv("ALICE_FOOD_RELIEF_TARGET_DAYS");
	return e ? std::clamp(float(std::atof(e)), 180.f, 720.f) : 450.f;
}();
static ve::vectorizable_buffer<float, dcon::province_id> food_relief_buf(uint32_t(1));
static uint32_t food_relief_provinces = 1;

// LOCAL: free subsistence score provided by the food relief programme (0..subsistence_score_life).
float food_relief_score(sys::state const& state, dcon::province_id p) {
	if(!food_relief || p.index() < 0 || size_t(p.index()) >= food_relief_provinces)
		return 0.f;
	return food_relief_buf.get(p);
}

static void update_food_relief(sys::state& state) {
	if(!food_relief)
		return;
	static dcon::commodity_id relief_grain{};
	if(!relief_grain) {
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			if(relief_grain || c == economy::money)
				return;
			auto const name = text::produce_simple_string(state, state.world.commodity_get_name(c));
			std::string lower = name;
			std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
			if(lower.find("grain") != std::string::npos)
				relief_grain = c;
		});
	}
	if(!relief_grain)
		return;
	if(state.world.province_size() > food_relief_provinces) {
		food_relief_buf = state.world.province_make_vectorizable_float_buffer();
		food_relief_provinces = state.world.province_size();
	}
	state.world.for_each_province([&](dcon::province_id p) { food_relief_buf.set(p, 0.f); });
	state.world.for_each_market([&](dcon::market_id m) {
		auto const stock = state.world.market_get_stockpile(m, relief_grain);
		auto const demand = state.world.market_get_demand(m, relief_grain);
		auto const price = state.world.market_get_price(m, relief_grain);
		if(!(stock > 0.f) || !(demand > 0.f) || !(price > 0.f) || !std::isfinite(stock) || !std::isfinite(demand) || !std::isfinite(price))
			return;
		auto const days = stock / demand;
		if(days <= food_relief_target_days)
			return;
		auto const qty = std::min(std::max(0.f, stock - food_relief_target_days * demand), food_relief_share * demand);
		if(!(qty > 0.f) || !std::isfinite(qty))
			return;
		auto const pay = qty * price;
		if(!std::isfinite(pay))
			return;
		auto const sid = state.world.market_get_zone_from_local_market(m);
		auto const n = state.world.state_instance_get_nation_from_state_ownership(sid);
		if(n) {
			auto const treasury = state.world.nation_get_treasury(n);
			if(std::isfinite(treasury))
				state.world.nation_set_treasury(n, treasury - pay);
		}
		state.world.market_set_stockpile(m, relief_grain, stock - qty);
		auto const cash = state.world.market_get_stockpile(m, economy::money);
		if(std::isfinite(cash))
			state.world.market_set_stockpile(m, economy::money, cash + pay);
		auto const ratio = std::clamp(qty / demand, 0.f, 1.f);
		province::for_each_province_in_state_instance(state, sid, [&](dcon::province_id pid) {
			if(size_t(pid.index()) < food_relief_provinces)
				food_relief_buf.set(pid, ratio * economy::subsistence_score_life);
		});
	});
}


// LOCAL EXPERIMENT (ALICE_EXP_MONEY_ANCHOR=1): monthly money-supply rule. If the total money stock
// exceeds ALICE_MONEY_ANCHOR_RATIO days of cost-valued GDP, the excess is removed from market cash
// and then from national banks. Diagnostic for the nominal anchor question; default off.
static bool const money_anchor = []() {
	auto e = std::getenv("ALICE_EXP_MONEY_ANCHOR");
	return e && std::atoi(e) != 0;
}();
static float const money_anchor_ratio = []() {
	auto e = std::getenv("ALICE_MONEY_ANCHOR_RATIO");
	return e ? std::clamp(float(std::atof(e)), 1.f, 1000.f) : 40.f;
}();

static void apply_money_anchor(sys::state& state) {
	if(!money_anchor)
		return;
	auto const ymd = state.current_date.to_ymd(state.start_date);
	if(ymd.day != 1)
		return;
	double Y = 0.0;
	state.world.for_each_market([&](dcon::market_id m) {
		for(uint32_t k = 1; k < state.world.commodity_size(); ++k) {
			dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
			if(c == economy::money)
				continue;
			auto const sup = double(state.world.market_get_supply(m, c));
			auto const cost = double(state.world.commodity_get_cost(c));
			if(sup > 0.0 && cost > 0.0 && std::isfinite(sup))
				Y += sup * cost;
		}
	});
	double M = 0.0;
	double market_total = 0.0;
	state.world.for_each_market([&](dcon::market_id m) {
		auto const mm = double(state.world.market_get_stockpile(m, economy::money));
		M += mm;
		if(mm > 0.0)
			market_total += mm;
		M += double(state.world.market_get_pop_investments(m));
		M += double(state.world.market_get_pop_dividends(m));
	});
	state.world.for_each_pop([&](dcon::pop_id p) { M += double(state.world.pop_get_savings(p)); });
	state.world.for_each_nation([&](dcon::nation_id n) {
		if(!state.world.nation_is_valid(n))
			return;
		M += double(state.world.nation_get_treasury(n));
		M += double(state.world.nation_get_national_bank(n));
		M += double(state.world.nation_get_private_investment(n));
	});
	state.world.for_each_province([&](dcon::province_id p) {
		M += double(state.world.province_get_rgo_bank(p));
		M += double(state.world.province_get_factory_bank(p));
		M += double(state.world.province_get_artisan_bank(p));
		for(int32_t i = 0; i < advanced_province_buildings::list::total; ++i)
			M += double(state.world.province_get_advanced_province_building_private_savings(p, i));
	});
	M += factory_input_escrow_total();
	if(!(Y > 0.0) || !std::isfinite(Y) || !std::isfinite(M))
		return;
	auto const target = double(money_anchor_ratio) * Y;
	if(M <= target)
		return;
	double excess = M - target;
	if(market_total > 0.0) {
		auto const take = std::min(excess, market_total);
		state.world.for_each_market([&](dcon::market_id m) {
			auto const mm = double(state.world.market_get_stockpile(m, economy::money));
			if(mm > 0.0)
				state.world.market_set_stockpile(m, economy::money, float(mm - take * mm / market_total));
		});
		excess -= take;
	}
	if(excess > 0.0) {
		double bank_total = 0.0;
		state.world.for_each_nation([&](dcon::nation_id n) {
			if(state.world.nation_is_valid(n))
				bank_total += std::max(0.f, state.world.nation_get_national_bank(n));
		});
		if(bank_total > 0.0) {
			auto const take = std::min(excess, bank_total);
			state.world.for_each_nation([&](dcon::nation_id n) {
				if(!state.world.nation_is_valid(n))
					return;
				auto const b = double(state.world.nation_get_national_bank(n));
				if(b > 0.0)
					state.world.nation_set_national_bank(n, float(b - take * b / bank_total));
			});
		}
	}
}


// LOCAL EXPERIMENT (ALICE_EXP_PRICE_FLOW_MIX=1): price sees flow supply plus ALICE_PRICE_FLOW_ALPHA
// of the merchant stockpile offer (the full-offer removal is ALICE_EXP_PRICE_FLOW_SUPPLY).
static bool const price_flow_mix = []() {
	auto e = std::getenv("ALICE_EXP_PRICE_FLOW_MIX");
	return e && std::atoi(e) != 0;
}();
static float const price_flow_alpha = []() {
	auto e = std::getenv("ALICE_PRICE_FLOW_ALPHA");
	return e ? std::clamp(float(std::atof(e)), 0.f, 1.f) : 0.2f;
}();

// ===== LOCAL FORK (not upstream) =====
// LOCAL EXPERIMENT (rejected as standalone; ALICE_EXP_EXPECTED_PROB_SMOOTHING): upstream adds 0.25
// to both the numerator and denominator of the expected trade probabilities. When both flows are
// much smaller than 0.25 the ratio tends to 1 regardless of the actual shortage. Default 0.25 keeps
// upstream behaviour. With 1e-6 the 1y control kept 452 factories while this arm kept 315; Pacific
// routes stayed at six, so the constant is only a symptom mask and must not be changed alone.
static float const expected_prob_smoothing = []() {
	auto e = std::getenv("ALICE_EXP_EXPECTED_PROB_SMOOTHING");
	return e ? std::clamp(float(std::atof(e)), 0.f, 100.f) : 0.25f;
}();


// LOCAL EXPERIMENT (ALICE_EXP_PRESIM_STOCKPILE=1): normalize RGO market stockpiles during
// presimulation to a band of days of demand. The upstream rule only enforces a floor, so a
// persistent presim surplus accumulates into a multi-year overhang. Default 0 keeps upstream.
static bool const presim_stockpile_band = []() {
	auto s = std::getenv("ALICE_EXP_PRESIM_STOCKPILE");
	return s && std::atoi(s) != 0;
}();
static bool const presim_stockpile_1y = []() {
	auto s = std::getenv("ALICE_EXP_PRESIM_STOCKPILE_1Y");
	return s && std::atoi(s) != 0;
}();

// ===== LOCAL FORK (not upstream) =====
// LOCAL EXPERIMENT (rejected as standalone; ALICE_EXP_STOCKPILE_OFFER_LOWER_BOUND=1): the upstream
// stockpile offer uses min(max(lower, stock_available), target). When the historical balance is
// negative, target can fall below the lower bound and the offer becomes zero even though a large
// stockpile exists. Restoring the lower bound clears stock (32.8M -> 27.0M grain) but lowers GDP
// (445k -> 415k), raises market money (17.9M -> 77.5M) and reduces trade; the cause is missing
// demand/purchasing power, not a stock-offer floor. Default 0 keeps upstream behaviour.
static bool const stockpile_offer_lower_bound = []() {
	auto s = std::getenv("ALICE_EXP_STOCKPILE_OFFER_LOWER_BOUND");
	return s && std::atoi(s) != 0;
}();

// ===== LOCAL FORK (not upstream) =====
// LOCAL EXPERIMENT (rejected as standalone; ALICE_EXP_STOCKPILE_PRICE_RESPONSE=1): make the
// merchant stockpile offer respond smoothly to the posted price relative to replacement cost.
// 1y seed 1234: GDP 445.0k -> 312.1k, clothes price 0.28 -> 15.2, grain stock 32.85M -> 37.26M,
// market money 17.9M -> 28.7M. Supply-side release without income/demand cannot clear stock.
// Default 0 keeps upstream behaviour.
static bool const stockpile_price_response = []() {
	auto s = std::getenv("ALICE_EXP_STOCKPILE_PRICE_RESPONSE");
	return s && std::atoi(s) != 0;
}();

// ===== LOCAL FORK (not upstream) =====
// LOCAL EXPERIMENT (ALICE_EXP_STOCK_RELEASE_PRICE=1): replace the merchant stock-offer rule with a
// price-driven supply curve. Upstream offers
//   min( max(D_hist * 0.1, stock * 1/1095) , offer_prev * 0.5 + balance * 0.4 + target * 0.1 )
// The second argument has a 0.5/day geometric memory and wins the min whenever production exceeds
// the merchant offer, so the offer decays even in a permanent surplus: measured grain has S/D
// 1.03-1.11 all year, stock -1.1%, but the offer falls 31,186 -> 8,480 (-73%) and the offer rate
// 0.100% -> 0.027%/day. This experiment replaces the whole min() and all three of its terms
// (offer_prev * 0.5, balance * 0.4, target * 0.1) as well as the fixed stock * 1/1095 turnover
// floor, with
//   release = D_hist * (price / max(cost, price_min)) ^ theta        (theta, default 1)
// then the pre-existing physical clamp min(stock, max(0, release)) at the call site applies.
// The merchant offers everything it holds when price is far above replacement cost and almost
// nothing when price is far below it. No anchor, no floor, no cap, no quota, no target stock days:
// cost enters only as the denominator of a ratio, and price * lambda and cost * lambda give the
// same release (scale invariance), so this cannot pull the posted price toward cost. The price
// update itself never reads commodity.cost unless ALICE_EXP_TARGET_PRICE / COST_PLUS / PRICE_RECOVERY
// are enabled, all of which are default-off.
//
// KNOWN OVERSHOOT - READ BEFORE ENABLING. This experiment closes the hoarding loop but NOT the
// price level. Under the default price rule the only flow balance is supply == demand, i.e.
// P/D + release/D == 1, so the implied stationary point is price/cost = 1 - P/D_hist, which is
// below 1 for every market where production does not fully cover demand. Measured P/D_hist on
// DEF_1234_20y is 0.04-0.49, i.e. the implied stationary price/cost is 0.5-0.96; a market already
// at 3.65x cost (driving branch, clothes 1926) would be pushed BELOW cost, not to it. That is an
// overshoot in the opposite direction, not a fix. The intended offsetting mechanism is the one the
// engine already has: gradient_employment_i() turns (revenue - inputs - wage) into an employment
// gradient, so negative profit sheds workers, output falls, P/D_hist rises and the stationary
// price/cost rises with it. For the investment margin use the existing ALICE_EXP_PROFIT_INVESTMENT
// flag. Run both arms before judging: see economy-model-demand-clearing-2026-11-12.md S14.
// Default 0 keeps upstream behaviour byte for byte.
static bool const stock_release_price = []() {
	auto s = std::getenv("ALICE_EXP_STOCK_RELEASE_PRICE");
	return s && std::atoi(s) != 0;
}();
// Release elasticity theta in release = D_hist * (price/cost)^theta. Only read when
// ALICE_EXP_STOCK_RELEASE_PRICE is on. 1.0 means "offer one day of demand at cost, proportionally
// more above cost". Lower values compress the response; higher values empty the warehouse faster.
static float const stock_release_elasticity = []() {
	auto s = std::getenv("ALICE_STOCK_RELEASE_ELASTICITY");
	return s ? std::clamp(float(std::atof(s)), 0.1f, 3.f) : 1.0f;
}();

// ===== LOCAL FORK (not upstream) =====
// LOCAL EXPERIMENT (ALICE_EXP_PRESIM_PRICE_MODE): diagnose the presimulation price collapse.
// Upstream applies change_fast() as price + price*delta*speed; with speed=4 a sufficiently
// negative signal makes the next price negative, which is then clamped to the 1e-12 floor.
// 0 = upstream, 1 = positive exponential fast step, 2 = exponential fast without the extra
// surplus ratio, 3 = normal-speed step, 4 = normal-speed step without the extra surplus ratio.
// Default 0 keeps upstream behaviour.
static int const presim_price_mode = []() {
	auto s = std::getenv("ALICE_EXP_PRESIM_PRICE_MODE");
	return s ? std::clamp(std::atoi(s), 0, 4) : 0;
}();
static float const presim_price_speed = []() {
	auto s = std::getenv("ALICE_PRESIM_PRICE_SPEED");
	return s ? std::clamp(float(std::atof(s)), 0.01f, 200.f) : 200.f;
}();

// LOCAL EXPERIMENT (ALICE_EXP_PRICE_ZERO_FLOW_HOLD=1): when the observed price inputs contain
// no supply and no demand, keep the posted price unchanged. Upstream's asymmetric smoothing
// creates a negative price step from (0, 0), which is a numerical artifact rather than a market
// signal. Default 0 keeps upstream behaviour.
static bool const price_zero_flow_hold = []() {
	auto s = std::getenv("ALICE_EXP_PRICE_ZERO_FLOW_HOLD");
	return s && std::atoi(s) != 0;
}();

// LOCAL EXPERIMENT (ALICE_EXP_PRICE_CURRENT_FLOW=1): drive the posted price from the current
// day's observed supply and demand instead of the one-day aggregated history. This removes the
// cobweb lag without changing the price rule, the speed, or any price level target. Default 0
// keeps upstream behaviour.
static bool const price_current_flow = []() {
	auto s = std::getenv("ALICE_EXP_PRICE_CURRENT_FLOW");
	return s && std::atoi(s) != 0;
}();

// ===== LOCAL FORK (not upstream) =====
// LOCAL EXPERIMENT (ALICE_EXP_PRICE_BALANCE=1): replace the additive-smoothed supply/demand
// ratio with a log-space balance step normalized by the market's current/historical flow scale.
// This is deliberately not a price target: it removes the numerical ghost that lets a 1e-43
// residual demand hold a price millions of times above cost. Default 0 keeps upstream behaviour.
static bool const price_balance = []() {
	auto s = std::getenv("ALICE_EXP_PRICE_BALANCE");
	return s && std::atoi(s) != 0;
}();
// ===== LOCAL EXPERIMENT (ALICE_EXP_PRICE_REGRESSION=1) =====
// Commodity side only. Adds a mean-reverting drift to the posted commodity price, in log space:
//
//   L_m   = median over commodities of [ ln(p) - ln(cost) ]     (per market, recomputed daily)
//   u     = ln(p) - ln(cost_c) - L_m
//   kappa = K0 + K1 * u^2 / (u^2 + U^2)                         (slow inside the band, fast outside)
//   p'    = p * exp(-kappa * u)                                 (applied after the market step)
//
// The target is cost_c * exp(L_m): the good's own cost scaled by the market's OWN level. The term is
// invariant under p -> lambda * p for every good of one market, so it exerts exactly zero force on
// any market-wide price level. Cross-market spreads -- what trade lives on -- therefore have zero
// drift from it by construction, which is the defence against the LEVEL_PRICE failure (trade 2-6%
// of default). It does not replace the market step and does not bound the price; it adds a velocity.
// A second consequence of the invariance: with an odd good count the median good gets u == 0 and
// therefore exactly zero step, so L_m's own trajectory -- and with it the cross-market level
// differences trade lives on -- keeps the dynamics it had without this term.
//
// Calibration (dod-econ/model/design-price-regression-2026-11-12.md, section 4):
//   K0 = 2e-4/day. Upper bound: the only existing anchor of this size (the labour blend at
//      economy.cpp:10789, weight 1e-4) has no recorded trade damage across the experiment ledger.
//      Lower bound: the default arm's grain cross-market median drifts ln(6.32e3/5.79e-7)/7300 =
//      3.2e-3/day; with a mispricing budget of e^8 that gives 3.2e-3/8 = 4e-4. Midpoint 2e-4.
//   K1 = 2e-2/day. Equal to price_properties::commodity::speed_multiplier (price.hpp:99), so the
//      reversion's COEFFICIENT can at most match the market step's coefficient. The per-day step is
//      kappa*u and therefore grows with the deviation -- that is the whole point (a pinned price
//      needs a repair, not a market signal). Sustained scarcity still wins inside the band: a good
//      with a permanent +2%/day market signal settles at u* ~ 3-4 (a 20-55x premium over the
//      market's own median), so the premium stays bounded instead of integrating without limit.
//   U  = 8. Measured within-market |ln(p/cost) - median| is 2.2-5.7 in the working arms, so a knee
//      at 8 leaves normal behaviour untouched; a floor-pinned price sits at |u| = 27.6.
//
// PRE-REGISTRATION (against DEF_1234_20y; R-lines are the falsification gates):
//   clothes at the cost*1e6 ceiling     87.5% (DEF 1856)   -> <= 5%
//   clothes p50 / cost                  4.62e6x (DEF 1856) -> 3-50x
//   sd(ln p) of grain                   3.86 (DEF 1846)    -> must fall but stay >= 1.5   [R1]
//   within-market mean|u|               2.9-5.7 (DEF)      -> converge toward ~2-4 (by design)
//   highest sustainable within-market
//     scarcity premium (u*)             unbounded today    -> ~e^4 = 55x                  [design]
//   adjacent-pair grain spread p50      0.46-0.55          -> essentially unchanged (zero drift)
//   paasche @1856                       384,200            -> 5-100
//   trade_volume                        324,700            -> >= 40% of default          [R2]
//   naval_transport_price / paasche     14.7 (TGT0)        -> < 1                         [R3]
// Falsification (any one rejects the arm): R1 sd(ln p) < 1.5, R2 trade < 40% of DEF,
// R3 transport/price > 1. Default 0 leaves the update bit-for-bit unchanged: nothing below runs
// and no buffer is allocated.
static bool const price_regression = []() {
	auto s = std::getenv("ALICE_EXP_PRICE_REGRESSION");
	return s ? std::atoi(s) != 0 : true;
}();
static float const price_regression_k0 = []() {
	auto s = std::getenv("ALICE_PRICE_REGRESSION_K0");
	return s ? std::clamp(float(std::atof(s)), 0.f, 1.f) : 2e-4f;
}();
static float const price_regression_k1 = []() {
	auto s = std::getenv("ALICE_PRICE_REGRESSION_K1");
	return s ? std::clamp(float(std::atof(s)), 0.f, 0.2f) : 2e-2f;
}();
static float const price_regression_u = []() {
	auto s = std::getenv("ALICE_PRICE_REGRESSION_U");
	return s ? std::clamp(float(std::atof(s)), 0.1f, 100.f) : 8.f;
}();
// File-scope scalar helper: deliberately outside price_properties so there is no ADL surprise and
// no header dependency. The vectorised path calls it through ve::apply below.
static float price_regression_kappa(float u) {
	float const u2 = u * u;
	float const uu = u2 + price_regression_u * price_regression_u;
	return price_regression_k0 + price_regression_k1 * (uu > 0.f ? u2 / uu : 0.f);
}
// Per-market logarithmic price level, the scale of the reversion target. Filled once per day before
// the commodity price loop and only touched when the switch is on.
static std::vector<float> price_regression_level;

// LOCAL EXPERIMENT (ALICE_EXP_MARKET_CASH=1): record the cost of goods sold as market purchases.
// Upstream never writes market purchases, so sales revenue accumulates in the market money pool.
// This is the first cash-in-advance step: a sale is matched by a purchase of equal value.
// LOCAL EXPERIMENT (ALICE_EXP_PRODUCER_SETTLEMENT=1): credit market purchases to a producer
// settlement account (national bank) and trade flows to a foreign account. Market money is only
// working capital; purchases are capped by its cash. Default 0 keeps upstream behaviour.
// LOCAL EXPERIMENT (ALICE_EXP_SELLER_PAYOUT=1): pay market sales to producer accounts using
// the reconstructed rgo/guild/factory output shares. Market money is then only working capital.
static bool const seller_payout = []() {
	auto s = std::getenv("ALICE_EXP_SELLER_PAYOUT");
	return s && std::atoi(s) != 0;
}();
// ===== LOCAL FORK (not upstream) =====
// LOCAL EXPERIMENT (ALICE_EXP_SELLER_PAYOUT_BUYER_BASE=1): when buyer escrow supplies the
// market's cash inflow, pay producers out of that same buyer payment rather than the separately
// recorded gross sales value. The two sides of the transaction then use one base. Default 0 keeps
// the historical seller-payout behaviour. Screened and rejected as a standalone fix: household
// goods spending is only 0.2-1.1% of recorded sales, so GDP fell to 132.5k (BUYER 305.9k).
static bool const seller_payout_buyer_base = []() {
	auto s = std::getenv("ALICE_EXP_SELLER_PAYOUT_BUYER_BASE");
	return s && std::atoi(s) != 0;
}();
// ===== LOCAL FORK (not upstream) =====
// LOCAL EXPERIMENT (ALICE_EXP_GROSS_SALES_BASE=1): the stockpile update sells
// total_supply * p_sell, but upstream records revenue only for the stockpile-offered
// merchants_supply. Direct production sold in the same clearing pass receives no sales
// revenue. Use the full cleared quantity for the sales/purchases base. Default 0 keeps
// upstream behaviour. Screened 1y seed 1234: the seller gap closes, but unbacked sales drive
// market money 17.9M -> 49.2M and net money 32.6M -> 65.4M; rejected as a standalone fix.
static bool const gross_sales_base = []() {
	auto s = std::getenv("ALICE_EXP_GROSS_SALES_BASE");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_CLEARING_LOOP=1): with seller payout on, let the market clearing
// account pay the full sales value to producers and carry the unfunded part as a bounded negative
// balance (trade credit) instead of capping the payout at the current cash. The transfer itself is
// money-conserving: market money falls by exactly what the producer banks gain.
static bool const clearing_loop = []() {
	auto e = std::getenv("ALICE_EXP_CLEARING_LOOP");
	return e && std::atoi(e) != 0;
}();
static float const clearing_credit_limit = []() {
	auto e = std::getenv("ALICE_CLEARING_CREDIT_LIMIT");
	return e ? std::clamp(float(std::atof(e)), 0.f, 1e9f) : 5000000.f;
}();
// LOCAL EXPERIMENT (ALICE_EXP_INVENTORY_FINANCE=1): credit producers with the value of unsold
// output (inventory investment) from the national bank, so factor income is paid on output value
// (realised sales + inventory change) rather than realised sales only. Default 0 = upstream.
static bool const inventory_finance = []() {
	auto s = std::getenv("ALICE_EXP_INVENTORY_FINANCE");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_RGO_FACTOR_INCOME=1): do not deduct the labour-price RGO wage from
// the rgo bank; the whole producer revenue is distributed to the rgo/rent token pools, so the
// RGO workers and landowners receive the factor income. Default 0 keeps upstream.
static bool const rgo_factor_income = []() {
	auto s = std::getenv("ALICE_EXP_RGO_FACTOR_INCOME");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_FINANCED_WAGE=1): pay factory wages from the day's actual inflow
// (realised sales + cash-limited inventory credit), so the bank can never pay out its stock.
static bool const financed_wage = []() {
	auto s = std::getenv("ALICE_EXP_FINANCED_WAGE");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_GOV_STOCKPILE_PURCHASE=1): the state buys market stock above a
// target days-of-demand at the market price, financed from the national bank (cash-limited),
// and holds it as a government stockpile. This is the final absorber for an unsold surplus.
static bool const gov_stockpile_purchase = []() {
	auto s = std::getenv("ALICE_EXP_GOV_STOCKPILE_PURCHASE");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_GOV_PURCHASE_SETTLEMENT=1): the daily budget debit includes the
// government goods bill, but the goods are delivered without a seller receipt. Reserve the goods
// portion of that debit in a government purchase escrow, pay the sellers of the units that actually
// cleared, and return the escrow residual to the treasury. The upstream nominal goods refund is
// replaced by that residual rather than added again. Default 0 keeps upstream behaviour.
static bool const gov_purchase_settlement = []() {
	auto s = std::getenv("ALICE_EXP_GOV_PURCHASE_SETTLEMENT");
	return s && std::atoi(s) != 0;
}();

bool government_purchase_settlement_enabled() {
	return gov_purchase_settlement;
}
// LOCAL EXPERIMENT (ALICE_CB_CREDIT_LIMIT): bounded central-bank inventory/working-capital credit.
// The national bank may go negative down to -limit; future sales repay it.
static float const cb_credit_limit = []() {
	auto s = std::getenv("ALICE_CB_CREDIT_LIMIT");
	return s ? std::max(0.f, float(std::atof(s))) : 50000000.f;
}();
static float const gov_stockpile_target_days = []() {
	auto s = std::getenv("ALICE_GOV_STOCKPILE_TARGET_DAYS");
	return s ? std::max(30.f, std::min(3650.f, float(std::atof(s)))) : 365.f;
}();
static std::vector<float> factory_bank_start;
static std::vector<float> financed_wage_bill;
float get_factory_bank_start(sys::state const& state, dcon::province_id p) {
	if(size_t(p.index()) >= factory_bank_start.size())
		return 0.f;
	return factory_bank_start[size_t(p.index())];
}
float get_financed_wage_bill(sys::state const& state, dcon::province_id p) {
	if(size_t(p.index()) >= financed_wage_bill.size())
		return 0.f;
	return financed_wage_bill[size_t(p.index())];
}
// LOCAL EXPERIMENT (ALICE_EXP_VALUE_ADDED_WAGE=1): set the labor-distribution target wage from
// factory value added per worker (labor_share x (output - inputs) / employment) instead of the
// life-needs cost that collapses with market prices. Default 0 = upstream.
static bool const value_added_wage = []() {
	auto s = std::getenv("ALICE_EXP_VALUE_ADDED_WAGE");
	return s && std::atoi(s) != 0;
}();
static float const value_added_labor_share = []() {
	auto s = std::getenv("ALICE_VALUE_ADDED_LABOR_SHARE");
	return s ? std::clamp(float(std::atof(s)), 0.f, 1.f) : 0.5f;
}();
static bool const producer_settlement = []() {
	auto s = std::getenv("ALICE_EXP_PRODUCER_SETTLEMENT");
	return s && std::atoi(s) != 0;
}();
static bool const market_cash = []() {
	auto s = std::getenv("ALICE_EXP_MARKET_CASH");
	return s && std::atoi(s) != 0;
}();

// LOCAL EXPERIMENT (ALICE_EXP_CLOSED_SETTLEMENT=1): close the market settlement account.
// The market money delta (earn - spend + refund) is split into a domestic part and a trade part.
// The domestic part is offset against the national bank; the trade part against a foreign
// settlement account. Per market: delta_market + delta_bank + delta_foreign = 0.
static bool const closed_settlement = []() {
	auto s = std::getenv("ALICE_EXP_CLOSED_SETTLEMENT");
	return s && std::atoi(s) != 0;
}();
static bool factory_input_settlement_active() {
	return factory_input_settlement && !seller_payout && !producer_settlement && !closed_settlement;
}
bool factory_input_settlement_enabled() {
	return factory_input_settlement;
}
static std::vector<float> foreign_settlement;

void reset_foreign_settlement(sys::state& state) {
	foreign_settlement.assign(state.world.nation_size(), 0.f);
}

float total_foreign_settlement() {
	float total = 0.f;
	for(float v : foreign_settlement)
		total += v;
	return total;
}

// LOCAL TRACE (ALICE_TRACE_MARKET_FLOW / ALICE_TRACE_GRAIN): monthly per-market flow identity
// and grain price decomposition. Read-only; no economic effect.
static bool const trace_market_flow = []() {
	auto s = std::getenv("ALICE_TRACE_MARKET_FLOW");
	return s && std::atoi(s) != 0;
}();
static bool const trace_household_clearing = []() {
	auto s = std::getenv("ALICE_TRACE_HOUSEHOLD_CLEARING");
	return s && std::atoi(s) != 0;
}();
static bool const trace_factory_input_settlement = []() {
	auto s = std::getenv("ALICE_TRACE_FACTORY_INPUT_SETTLEMENT");
	return s && std::atoi(s) != 0;
}();
// ===== LOCAL FORK (not upstream) =====
// LOCAL TRACE (ALICE_TRACE_BUYER_LEDGER=1): monthly, read-only decomposition of market demand
// by buyer category at current prices. The market only records one aggregate demand quantity and
// one sales value, so this makes explicit which buyers are represented in that value.
static bool const trace_buyer_ledger = []() {
	auto s = std::getenv("ALICE_TRACE_BUYER_LEDGER");
	return s && std::atoi(s) != 0;
}();
// LOCAL TRACE (ALICE_TRACE_ECON_SHADOWPAY=1): read-only buyer-category and market-cash ledger.
// It records registered quantities, the exact household portion, and the observed cash-side fields;
// it does not infer that registered demand was paid.
static bool const trace_econ_shadowpay = []() {
	auto s = std::getenv("ALICE_TRACE_ECON_SHADOWPAY");
	return s && std::atoi(s) != 0;
}();
// ===== LOCAL FORK (not upstream) =====
// LOCAL TRACE (ALICE_TRACE_GOV_CASH=1): read-only S2 audit of the government cash chain. It keeps
// the budget estimate, the actual treasury debit, registered government demand, the goods added to
// government stockpiles, and the refund separate. It also records whether the market money account
// changed during the government settlement stage; the current code does not use that account for
// government purchases, so a zero delta is evidence of a missing seller receipt, not a payment.
static bool const trace_gov_cash = []() {
	auto s = std::getenv("ALICE_TRACE_GOV_CASH");
	return s && std::atoi(s) != 0;
}();
struct gov_budget_day_snapshot {
	double base_budget = 0.0;
	double admin_est = 0.0;
	double army_est = 0.0;
	double navy_est = 0.0;
	double construction_est = 0.0;
	double stockpile_est = 0.0;
	double other_est = 0.0;
	double total_est = 0.0;
	double required_funding = 0.0;
	double additional_funding = 0.0;
	double spending_scale = 0.0;
	double budget_debit = 0.0;
	double treasury_after_interest = 0.0;
	double treasury_after_budget_debit = 0.0;
	double treasury_after_financing = 0.0;
	double treasury_before_admin_refund = 0.0;
	double admin_refund = 0.0;
	double refund_goods_nominal = 0.0;
	double refund_overseas_nominal = 0.0;
	double refund_total_nominal = 0.0;
	double refund_total_paid = 0.0;
	double treasury_after_refund = 0.0;
	double demand_qty = 0.0;
	double registered_value = 0.0;
	double bought_qty = 0.0;
	double bought_value = 0.0;
	double stockpile_added_qty = 0.0;
	double stockpile_added_value = 0.0;
	double market_money_delta_gov_stage = 0.0;
	double seller_receipt_producers = 0.0;
	double seller_receipt_merchants = 0.0;
	double seller_receipt_total = 0.0;
	double gov_purchase_reserved = 0.0;
	double gov_purchase_value = 0.0;
	double gov_purchase_unallocated = 0.0;
	double gov_purchase_batch_unmatched = 0.0;
	double gov_purchase_refund = 0.0;
	bool valid = false;
};
struct gov_market_good_day_snapshot {
	uint32_t nation_index = 0;
	double army_demand_qty = 0.0;
	double navy_demand_qty = 0.0;
	double construction_demand_qty = 0.0;
	double stockpile_demand_qty = 0.0;
	double total_demand_qty = 0.0;
	double registered_value = 0.0;
	double price = 0.0;
	double spending_scale = 0.0;
	double sat = 0.0;
	double army_bought_qty = 0.0;
	double navy_bought_qty = 0.0;
	double construction_bought_qty = 0.0;
	double stockpile_bought_qty = 0.0;
	double total_bought_qty = 0.0;
	double stockpile_added_qty = 0.0;
	double stockpile_added_value = 0.0;
	double refund_nominal = 0.0;
	double seller_receipt_producers = 0.0;
	double seller_receipt_merchants = 0.0;
	double seller_receipt_total = 0.0;
	double purchase_value = 0.0;
	double unallocated_value = 0.0;
	double escrow_before = 0.0;
	double escrow_after = 0.0;
	double seller_batch_quantity = 0.0;
	double seller_batch_paid = 0.0;
	double seller_batch_unmatched = 0.0;
	bool valid = false;
};
static std::vector<gov_budget_day_snapshot> gov_budget_day;
static std::vector<gov_market_good_day_snapshot> gov_market_good_day;
static std::vector<double> gov_market_money_before;
static std::vector<double> gov_market_money_after;
static FILE* gov_cash_file = nullptr;
static FILE* gov_budget_file = nullptr;
static bool gov_cash_files_init = false;
static bool gov_cash_trace_active();
static void ensure_gov_cash_trace_size(sys::state& state);
// LOCAL TRACE (ALICE_TRACE_PRIVATE_CONSTRUCTION=1): per-market/commodity decomposition of
// private construction demand after the daily market clear. Read-only; no economic effect.
static bool const trace_private_construction = []() {
	auto s = std::getenv("ALICE_TRACE_PRIVATE_CONSTRUCTION");
	return s && std::atoi(s) != 0;
}();
static bool const trace_grain = []() {
	auto s = std::getenv("ALICE_TRACE_GRAIN");
	return s && std::atoi(s) != 0;
}();

struct market_flow_snapshot {
	float money_before = 0.f;
	float money_after = 0.f;
	float sales = 0.f;
	float buyer_payment = 0.f;
	float purchases = 0.f;
	float exports = 0.f;
	float imports = 0.f;
	float investments = 0.f;
	float unused_dividends = 0.f;
	float dividends = 0.f;
	float reinvest = 0.f;
	float debt = 0.f;
	float ship_build = 0.f;
	float ship_maint = 0.f;
	float refund = 0.f;
	float arb_pos = 0.f;
	float arb_neg = 0.f;
	float payout = 0.f;
	float gov_receipt = 0.f;
};
static std::vector<market_flow_snapshot> market_flow_snap;
// LOCAL TRACE: per-market/per-commodity transaction snapshot for the canonical quantity
// comparison. This is written only when ALICE_TRACE_ECON_CLOSURE is enabled and is cleared at
// the start of each observed day. The three quantities below deliberately stay separate:
// cleared_qty is what buyers actually received, sold_qty is what the market recorded as sold,
// and supply_qty/merchant_qty expose the two supply bases used by the clearing pass.
struct econ_market_good_snapshot {
	float sold_qty = 0.f;
	float cleared_qty = 0.f;
	float supply_qty = 0.f;
	float merchant_qty = 0.f;
	float merchant_sold_qty = 0.f;
	float direct_sold_qty = 0.f;
	float direct_unsold_qty = 0.f;
	float stock_before_clear = 0.f;
	float stock_after_clear = 0.f;
	float spoiled_qty = 0.f;
	float sales_value = 0.f;
	float price = 0.f;
};
// ===== LOCAL FORK (not upstream) =====
// LOCAL TRACE (ALICE_TRACE_ECON_CLOSURE=1): read-only day-end reconciliation. It does not
// change market behaviour; it records the money and goods identities that the settlement
// experiments keep breaking. Presimulation is excluded unless explicitly requested because
// those 730 days are a construction phase rather than the observed economy.
static bool const trace_econ_closure = []() {
	auto s = std::getenv("ALICE_TRACE_ECON_CLOSURE");
	return s && std::atoi(s) != 0;
}();
static bool const trace_econ_closure_presim = []() {
	auto s = std::getenv("ALICE_TRACE_ECON_CLOSURE_PRESIM");
	return s && std::atoi(s) != 0;
}();
struct econ_money_snapshot {
	double market = 0.0;
	double savings = 0.0;
	double treasury = 0.0;
	double bank = 0.0;
	double gov_escrow = 0.0;
	double factory_input_escrow = 0.0;
	double trade_credit = 0.0;
	double rgo = 0.0;
	double factory = 0.0;
	double artisan = 0.0;
	double rent = 0.0;
	double private_investment = 0.0;
	double pop_investment = 0.0;
	double pop_dividend = 0.0;
	double total() const {
		return market + savings + treasury + bank + gov_escrow + factory_input_escrow + rgo + factory + artisan + rent
			+ private_investment + pop_investment + pop_dividend - trade_credit;
	}
};
static econ_money_snapshot econ_money_day_open;
static bool econ_money_day_open_valid = false;
static econ_money_snapshot econ_money_last_close;
static bool econ_money_last_close_valid = false;
static std::vector<double> econ_goods_day_start;
static std::vector<double> econ_goods_last_close;
static std::vector<market_flow_snapshot> econ_market_day;
static std::vector<econ_market_good_snapshot> econ_market_good_day;
static FILE* market_flow_file = nullptr;
static bool market_flow_file_init = false;
static FILE* grain_trace_file = nullptr;
static bool grain_trace_file_init = false;
static dcon::commodity_id grain_commodity{};
static bool grain_commodity_init = false;
static bool const trace_grain_flow = []() {
	auto s = std::getenv("ALICE_TRACE_GRAIN_FLOW");
	return s && std::atoi(s) != 0;
}();
// LOCAL TRACE (ALICE_TRACE_NEEDS_CALIB=1): monthly per-commodity comparison of the full need
// (weight = 1) with registered demand and production. Read-only; no economic effect.
static bool const trace_needs_calib = []() {
	auto s = std::getenv("ALICE_TRACE_NEEDS_CALIB");
	return s && std::atoi(s) != 0;
}();
static FILE* needs_calib_file = nullptr;
static bool needs_calib_init = false;
static FILE* grain_flow_file = nullptr;
static bool grain_flow_file_init = false;
static std::string last_grain_flow_date;
static std::vector<float> prev_grain_stockpile;
// LOCAL CANDIDATE (ALICE_EXP_LEVEL_PRICE=1): one switch for the two-part fix that the evidence
// ledger in dod-econ/model/design-price-as-level-function-2026-11-12.md supports. It bundles:
//   1. the price becomes a level function of the CURRENT state (cost x sqrt(D/S)) instead of an
//      integral of past imbalances, so ln(p) stops being the accumulated history of flow errors;
//   2. the stock-days term is off, i.e. the author's 2023 form without the 1/5x-5x clamp;
//   3. needs weights stop being driven by price. That drift term divides by 10'000 and was
//      calibrated when a normal price was 1e-5 of cost, so once prices are sane it drives the
//      weight -- and with it registered demand -- to zero (1,631 vs 115,874 units of grain).
// Measured three seeds x ten years: satisfaction 0.324i vs 0.138 for the default, price level
// 0.64 vs 159,234, market cash positive instead of -4.09e13, seed spread under 1%.
// No anchor, no band, no cap, no target, no forced settlement. Default off.
static bool const level_price_package = []() {
	auto s = std::getenv("ALICE_EXP_LEVEL_PRICE");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_PRICE_RECOVERY=1): add an absolute price-adjustment term scaled by
// the commodity base cost, so a near-zero price can still respond to demand/supply. The term is
// symmetric (delta can be negative) and is zero when supply == demand; cost is a unit scale, not
// a floor or anchor. Default 0 keeps upstream.
static bool const target_price = []() {
	auto s = std::getenv("ALICE_EXP_TARGET_PRICE");
	return (s && std::atoi(s) != 0) || level_price_package;
}();
static float const target_price_speed = []() {
	auto s = std::getenv("ALICE_TARGET_PRICE_SPEED");
	return s ? std::clamp(float(std::atof(s)), 0.0001f, 0.1f) : 0.005f;
}();
// LOCAL EXPERIMENT (ALICE_EXP_PRICE_FLOW_SUPPLY=1): the price update sees flow supply
// (production and imports) instead of supply that includes the merchant stockpile offer.
// With the offer included, a large inventory permanently depresses its own price, which makes
// the inventory worthless and prevents it from ever being sold. Default 0 = upstream.
static bool const price_flow_supply = []() {
	auto s = std::getenv("ALICE_EXP_PRICE_FLOW_SUPPLY");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_COST_PLUS_PRICE=1): price converges to cost x (1 + markup)
// instead of reacting to supply and demand. Quantities then clear through inventory and
// production, and the price level is the same one used to value GDP and to pay wages.
static bool const cost_plus_price = []() {
	auto s = std::getenv("ALICE_EXP_COST_PLUS_PRICE");
	return s && std::atoi(s) != 0;
}();
static float const cost_plus_markup = []() {
	auto s = std::getenv("ALICE_COST_PLUS_MARKUP");
	return s ? std::clamp(float(std::atof(s)), -0.5f, 2.f) : 0.f;
}();
static float const cost_plus_speed = []() {
	auto s = std::getenv("ALICE_COST_PLUS_SPEED");
	return s ? std::clamp(float(std::atof(s)), 0.0001f, 1.f) : 0.02f;
}();
// LOCAL EXPERIMENT: apply cost-plus pricing during presimulation as well, so the 730-day presim
// does not run at 1pct-of-cost prices while cost-valued wages are already at cost level.
static bool const cost_plus_presim = []() {
	auto s = std::getenv("ALICE_COST_PLUS_PRESIM");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_HOUSEHOLD_TRANSFER=1): the state redistributes a share of daily
// cost-valued GDP from its cash balances to households, in proportion to population. Prices and
// wages keep upstream behaviour; the transfer only monetises households so industrial sales can
// rise. Cash-limited by treasury and national bank: no money is created.
static bool const household_transfer = []() {
	auto s = std::getenv("ALICE_EXP_HOUSEHOLD_TRANSFER");
	return s && std::atoi(s) != 0;
}();
static float const household_transfer_rate = []() {
	auto s = std::getenv("ALICE_HOUSEHOLD_TRANSFER_RATE");
	return s ? std::clamp(float(std::atof(s)), 0.0001f, 1.f) : 0.1f;
}();

// LOCAL EXPERIMENT (ALICE_EXP_RENT_TO_INVESTMENT=1): the private building savings pool of local
// cities and towns is idle when city expansion is not profitable. Move a fraction of it per day
// into the nation's private investment pool, so it funds factory construction instead of sitting
// on the books. Cash-conserving; default 0 = upstream.
static bool const rent_to_investment = []() {
	auto s = std::getenv("ALICE_EXP_RENT_TO_INVESTMENT");
	return s && std::atoi(s) != 0;
}();
static float const rent_to_investment_rate = []() {
	auto s = std::getenv("ALICE_RENT_TO_INVESTMENT_RATE");
	return s ? std::clamp(float(std::atof(s)), 0.0001f, 0.2f) : 0.01f;
}();

static void apply_rent_to_investment(sys::state& state) {
	if(!rent_to_investment)
		return;
	state.world.for_each_province([&](dcon::province_id p) {
		auto const pool = state.world.province_get_advanced_province_building_private_savings(p, advanced_province_buildings::list::local_cities_and_towns);
		if(!(pool > 0.f) || !std::isfinite(pool))
			return;
		auto const n = state.world.province_get_nation_from_province_ownership(p);
		if(!n)
			return;
		auto const move = pool * rent_to_investment_rate;
		if(!(move > 0.f) || !std::isfinite(move))
			return;
		state.world.province_set_advanced_province_building_private_savings(p, advanced_province_buildings::list::local_cities_and_towns, pool - move);
		state.world.nation_set_private_investment(n, state.world.nation_get_private_investment(n) + move);
	});
}

static void apply_household_transfer(sys::state& state) {
	if(!household_transfer)
		return;
	double gdp = 0.0;
	state.world.for_each_market([&](dcon::market_id m) {
		for(uint32_t k = 1; k < state.world.commodity_size(); ++k) {
			dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
			if(c == economy::money)
				continue;
			auto const sup = double(state.world.market_get_supply(m, c));
			auto const cost = double(state.world.commodity_get_cost(c));
			if(sup > 0.0 && cost > 0.0 && std::isfinite(sup))
				gdp += sup * cost;
		}
	});
	if(!(gdp > 0.0) || !std::isfinite(gdp))
		return;
	double const budget = double(household_transfer_rate) * gdp;
	if(!(budget > 0.0) || !std::isfinite(budget))
		return;

	auto const nation_count = state.world.nation_size();
	std::vector<double> pop_by_nation(size_t(nation_count), 0.0);
	state.world.for_each_pop([&](dcon::pop_id p) {
		auto const prov = state.world.pop_get_province_from_pop_location(p);
		auto const n = state.world.province_get_nation_from_province_ownership(prov);
		if(n && size_t(n.index()) < pop_by_nation.size())
			pop_by_nation[size_t(n.index())] += double(state.world.pop_get_size(p));
	});
	double total_pop = 0.0;
	for(auto v : pop_by_nation)
		total_pop += v;
	if(!(total_pop > 0.0) || !std::isfinite(total_pop))
		return;

	double const per_capita = budget / total_pop;
	std::vector<double> per_capita_nation(size_t(nation_count), 0.0);
	double transferred = 0.0;
	state.world.for_each_nation([&](dcon::nation_id n) {
		if(!state.world.nation_is_valid(n))
			return;
		auto const idx = size_t(n.index());
		if(idx >= pop_by_nation.size() || !(pop_by_nation[idx] > 0.0))
			return;
		auto const desired = per_capita * pop_by_nation[idx];
		auto const treasury = double(state.world.nation_get_treasury(n));
		auto const bank = double(state.world.nation_get_national_bank(n));
		auto const available = std::max(0.0, treasury) + std::max(0.0, bank);
		auto const actual = std::min(desired, available);
		if(!(actual > 0.0) || !std::isfinite(actual))
			return;
		auto const from_treasury = std::min(actual, std::max(0.0, treasury));
		auto const from_bank = actual - from_treasury;
		state.world.nation_set_treasury(n, float(double(state.world.nation_get_treasury(n)) - from_treasury));
		state.world.nation_set_national_bank(n, float(double(state.world.nation_get_national_bank(n)) - from_bank));
		per_capita_nation[idx] = actual / pop_by_nation[idx];
		transferred += actual;
	});
	if(!(transferred > 0.0) || !std::isfinite(transferred))
		return;
	state.world.for_each_pop([&](dcon::pop_id p) {
		auto const prov = state.world.pop_get_province_from_pop_location(p);
		auto const n = state.world.province_get_nation_from_province_ownership(prov);
		if(!n || size_t(n.index()) >= per_capita_nation.size())
			return;
		auto const per = per_capita_nation[size_t(n.index())];
		if(!(per > 0.0))
			return;
		auto const size = double(state.world.pop_get_size(p));
		state.world.pop_set_savings(p, float(double(state.world.pop_get_savings(p)) + size * per));
	});
}
// LOCAL EXPERIMENT (ALICE_EXP_PRICE_INCOME_INDEX=1): re-index the price of labour by the same
// output-price index, on the same day, so a change in the commodity price level does not change
// real wages (and so nominal income can fund a cost-level basket). Default 0 = upstream.
static bool const price_income_index = []() {
	auto s = std::getenv("ALICE_EXP_PRICE_INCOME_INDEX");
	return s && std::atoi(s) != 0;
}();
// Which index to re-scale the price of labour by: "basket" = the worker's life+everyday basket
// cost (the worker's cost of living), "output" = value-weighted market price / cost.
static bool const price_index_basket = []() {
	auto s = std::getenv("ALICE_PRICE_INCOME_INDEX_MODE");
	return s ? std::string_view(s) != std::string_view("output") : true;
}();
static ve::vectorizable_buffer<float, dcon::market_id> price_level_now(uint32_t(1));
static ve::vectorizable_buffer<float, dcon::market_id> price_level_prev(uint32_t(1));
static bool price_level_buffers_ready = false;
static uint32_t price_level_markets = 0;

// Cost of the worker's life+everyday basket at the market's current prices. This is the same
// index the labour price control and the pops' required budget use, so a change in this index is
// exactly a change in the worker's cost of living.
static void refresh_price_level(sys::state& state) {
	if(!price_income_index)
		return;
	auto const n = state.world.market_size();
	if(!price_level_buffers_ready || price_level_markets < n) {
		price_level_now = state.world.market_make_vectorizable_float_buffer();
		price_level_prev = state.world.market_make_vectorizable_float_buffer();
		price_level_markets = n;
		price_level_buffers_ready = true;
	}
	auto const worker_type = state.culture_definitions.primary_factory_worker;
	state.world.for_each_market([&](dcon::market_id m) {
		double lvl_d = 0.0;
		if(price_index_basket) {
			auto const life = double(state.world.market_get_life_needs_costs(m, worker_type));
			auto const everyday = double(state.world.market_get_everyday_needs_costs(m, worker_type));
			lvl_d = life + everyday;
		} else {
			double num = 0.0;
			double den = 0.0;
			for(uint32_t k = 1; k < state.world.commodity_size(); ++k) {
				dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
				auto const cost = double(state.world.commodity_get_cost(c));
				if(!(cost > 0.0))
					continue;
				auto const sup = double(state.world.market_get_supply(m, c));
				auto const pr = double(state.world.market_get_price(m, c));
				if(!(sup > 0.0) || !(pr > 0.0) || !std::isfinite(sup) || !std::isfinite(pr))
					continue;
				num += sup * pr;
				den += sup * cost;
			}
			lvl_d = den > 0.0 ? num / den : 0.0;
		}
		float lvl = (lvl_d > 0.0 && std::isfinite(lvl_d)) ? float(lvl_d) : 0.f;
		if(!(lvl > 0.f) || !std::isfinite(lvl))
			lvl = price_level_prev.get(m);
		price_level_now.set(m, lvl);
	});
}
static float const target_price_stock_days = []() {
	auto s = std::getenv("ALICE_TARGET_PRICE_STOCK_DAYS");
	return s ? std::clamp(float(std::atof(s)), 1.f, 3650.f) : 30.f;
}();
static float const target_price_flow_elast = []() {
	auto s = std::getenv("ALICE_TARGET_PRICE_FLOW_ELAST");
	return s ? std::clamp(float(std::atof(s)), 0.f, 2.f) : 0.5f;
}();
static float const target_price_stock_elast = []() {
	auto s = std::getenv("ALICE_TARGET_PRICE_STOCK_ELAST");
	return s ? std::clamp(float(std::atof(s)), 0.f, 2.f)
		: (level_price_package ? 0.f : 0.2f); // the package is the plain cost x sqrt(D/S) form
}();

static bool const price_recovery = []() {
	auto s = std::getenv("ALICE_EXP_PRICE_RECOVERY");
	return s && std::atoi(s) != 0;
}();
static float const price_recovery_speed = []() {
	auto s = std::getenv("ALICE_PRICE_RECOVERY_SPEED");
	return s ? std::clamp(float(std::atof(s)), 0.f, 0.1f) : 0.005f;
}();
// LOCAL EXPERIMENT (ALICE_EXP_DEFICIT_PRICE_RECOVERY=1): in markets where current demand exceeds
// current supply and the price is below 1% of cost, add a cost-scaled recovery term driven by the
// current imbalance. This is a zero-singularity price-discovery fix, not a global price floor.
static bool const deficit_price_recovery = []() {
	auto s = std::getenv("ALICE_EXP_DEFICIT_PRICE_RECOVERY");
	return s && std::atoi(s) != 0;
}();
static float const deficit_price_recovery_speed = []() {
	auto s = std::getenv("ALICE_DEFICIT_PRICE_RECOVERY_SPEED");
	return s ? std::clamp(float(std::atof(s)), 0.0001f, 0.05f) : 0.005f;
}();

// ===== LOCAL FORK (not upstream) =====
// LOCAL EXPERIMENT (ALICE_EXP_INITIAL_LABOR_PRICE): upstream initializes every labor price at
// 0.0001 while commodity costs are of order 1-20. Test whether this nominal mismatch is what
// forces the presimulation into a low-wage / low-price state. The default preserves upstream.
static float const initial_labor_price = []() {
	auto s = std::getenv("ALICE_EXP_INITIAL_LABOR_PRICE");
	return s ? std::clamp(float(std::atof(s)), 1e-8f, 1.f) : 0.0001f;
}();

static bool const trace_joint_clear = []() {
	auto s = std::getenv("ALICE_TRACE_JOINT_CLEAR");
	return s && std::atoi(s) != 0;
}();
static FILE* joint_clear_file = nullptr;
static bool joint_clear_file_init = false;
static std::string last_joint_clear_date;
static std::vector<dcon::commodity_id> joint_clear_goods;
static bool joint_clear_goods_init = false;

static void init_joint_clear_goods(sys::state& state) {
	if(joint_clear_goods_init)
		return;
	joint_clear_goods_init = true;
	auto const list = std::getenv("ALICE_JOINT_CLEAR_GOODS");
	if(!list)
		return;
	std::string names(list);
	size_t start = 0;
	while(start < names.size()) {
		auto const end = names.find(',', start);
		auto token = names.substr(start, end == std::string::npos ? std::string::npos : end - start);
		std::string lower = token;
		std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
		while(!lower.empty() && lower.front() == ' ') lower.erase(lower.begin());
		while(!lower.empty() && lower.back() == ' ') lower.pop_back();
		if(!lower.empty()) {
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money) return;
				auto const name = text::produce_simple_string(state, state.world.commodity_get_name(c));
				std::string n = name;
				std::transform(n.begin(), n.end(), n.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
				if(n.find(lower) != std::string::npos && std::find(joint_clear_goods.begin(), joint_clear_goods.end(), c) == joint_clear_goods.end())
					joint_clear_goods.push_back(c);
			});
		}
		if(end == std::string::npos) break;
		start = end + 1;
	}
}

static bool const trace_price_decomp = []() {
	auto s = std::getenv("ALICE_TRACE_PRICE_DECOMP");
	return s && std::atoi(s) != 0;
}();
static FILE* price_decomp_file = nullptr;
static bool price_decomp_file_init = false;
static std::string last_price_decomp_date;
static std::vector<dcon::commodity_id> price_decomp_goods;
static bool price_decomp_goods_init = false;

static void init_price_decomp_goods(sys::state& state) {
	if(price_decomp_goods_init && !price_decomp_goods.empty())
		return;
	price_decomp_goods_init = true;
	// LOCAL TRACE: commodity ids are usable before localization is loaded, unlike display names.
	auto const id_list = std::getenv("ALICE_PRICE_DECOMP_GOOD_IDS");
	if(id_list) {
		std::string ids(id_list);
		size_t id_start = 0;
		while(id_start < ids.size()) {
			auto const id_end = ids.find(',', id_start);
			auto const token = ids.substr(id_start, id_end == std::string::npos ? std::string::npos : id_end - id_start);
			char* parse_end = nullptr;
			long const value = std::strtol(token.c_str(), &parse_end, 10);
			if(parse_end != token.c_str() && value > 0 && value < long(state.world.commodity_size())) {
				dcon::commodity_id c{ dcon::commodity_id::value_base_t(int(value)) };
				if(c != economy::money && std::find(price_decomp_goods.begin(), price_decomp_goods.end(), c) == price_decomp_goods.end())
					price_decomp_goods.push_back(c);
			}
			if(id_end == std::string::npos)
				break;
			id_start = id_end + 1;
		}
	}
	auto const list = std::getenv("ALICE_PRICE_DECOMP_GOODS");
	if(list) {
		std::string names(list);
		size_t start = 0;
		while(start < names.size()) {
			auto const end = names.find(',', start);
			auto token = names.substr(start, end == std::string::npos ? std::string::npos : end - start);
			std::string lower = token;
			std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
			while(!lower.empty() && lower.front() == ' ')
				lower.erase(lower.begin());
			while(!lower.empty() && lower.back() == ' ')
				lower.pop_back();
			if(!lower.empty()) {
				state.world.for_each_commodity([&](dcon::commodity_id c) {
					if(c == economy::money)
						return;
					auto const name = text::produce_simple_string(state, state.world.commodity_get_name(c));
					std::string n = name;
					std::transform(n.begin(), n.end(), n.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
					if(n.find(lower) != std::string::npos && std::find(price_decomp_goods.begin(), price_decomp_goods.end(), c) == price_decomp_goods.end())
						price_decomp_goods.push_back(c);
				});
			}
			if(end == std::string::npos)
				break;
			start = end + 1;
		}
	}
	if(price_decomp_goods.empty())
		price_decomp_goods_init = false;
}

// ===== LOCAL FORK (not upstream) =====
// LOCAL TRACE (ALICE_TRACE_PRICE_UPDATE=1): record the actual commodity price update path.
// This is read-only and reuses ALICE_PRICE_DECOMP_GOODS for commodity selection. The optional
// ALICE_PRICE_UPDATE_MARKETS limits output to a comma-separated list of market indices.
// The presimulation date is fixed at the scenario start, so date_offset is the useful time key.
static bool const trace_price_update = []() {
	auto s = std::getenv("ALICE_TRACE_PRICE_UPDATE");
	return s && std::atoi(s) != 0;
}();
static FILE* price_update_file = nullptr;
static bool price_update_file_init = false;
static std::mutex price_update_mutex;
static std::vector<int> price_update_markets;
static bool price_update_markets_init = false;

static void init_price_update_trace(sys::state& state) {
	if(!trace_price_update)
		return;
	init_price_decomp_goods(state);
	if(!price_update_markets_init) {
		price_update_markets_init = true;
		auto const list = std::getenv("ALICE_PRICE_UPDATE_MARKETS");
		if(list) {
			std::string names(list);
			size_t start = 0;
			while(start < names.size()) {
				auto const end = names.find(',', start);
				auto const token = names.substr(start, end == std::string::npos ? std::string::npos : end - start);
				char* parse_end = nullptr;
				long const value = std::strtol(token.c_str(), &parse_end, 10);
				if(parse_end != token.c_str() && value >= 0 && value <= std::numeric_limits<int>::max())
					price_update_markets.push_back(int(value));
				if(end == std::string::npos)
					break;
				start = end + 1;
			}
		}
	}
	if(price_update_file_init)
		return;
	price_update_file_init = true;
	auto const path = std::getenv("ALICE_PRICE_UPDATE_FILE");
	if(path) {
		price_update_file = fopen(path, "w");
		if(price_update_file)
			fprintf(price_update_file, "date,date_offset,presim,stage,market,owner,good,good_id,current_price,cost,price_over_cost,agg_supply,agg_demand,flow_supply,flow_demand,current_supply,current_demand,stockpile,stockpile_sales,change_fast,damped_change,ratio_mult,next_before_clamp,next_after_clamp,at_floor,confidence,presim_price_mode\n");
	}
}

static bool price_update_market_selected(dcon::market_id m) {
	return price_update_markets.empty() || std::find(price_update_markets.begin(), price_update_markets.end(), int(m.index())) != price_update_markets.end();
}

static bool const trace_pop_demand = []() {
	auto s = std::getenv("ALICE_TRACE_POP_DEMAND");
	return s && std::atoi(s) != 0;
}();
static FILE* pop_demand_file = nullptr;
static bool pop_demand_file_init = false;
static std::string last_pop_demand_date;

static bool const trace_rgo_subsistence = []() {
	auto s = std::getenv("ALICE_TRACE_RGO_SUBSISTENCE");
	return s && std::atoi(s) != 0;
}();
static FILE* rgo_subsistence_file = nullptr;
static bool rgo_subsistence_file_init = false;
static std::string last_rgo_subsistence_date;

// LOCAL EXPERIMENT (ALICE_EXP_RESERVATION_WAGE=1): labor supply participation falls when the
// local wage is below the cost of the worker's life + everyday needs. This is a supply curve,
// not a wage floor: the wage itself is still set by the labor market.
static bool const reservation_wage = []() {
	auto s = std::getenv("ALICE_EXP_RESERVATION_WAGE");
	return s && std::atoi(s) != 0;
}();
static bool const trace_labor_reservation = []() {
	auto s = std::getenv("ALICE_TRACE_LABOR_RESERVATION");
	return s && std::atoi(s) != 0;
}();
static FILE* labor_reservation_file = nullptr;
static bool labor_reservation_file_init = false;
static std::string last_labor_trace_date;

static dcon::pop_type_id reservation_pop_type(sys::state const& state, int32_t lt) {
	switch(lt) {
	case labor::basic_education:
		return state.culture_definitions.secondary_factory_worker;
	case labor::high_education:
		return state.culture_definitions.bureaucrat;
	case labor::guild_education:
		return state.culture_definitions.artisans;
	case labor::high_education_and_accepted:
		return state.culture_definitions.bureaucrat;
	default:
		return state.culture_definitions.laborers;
	}
}

static float labor_reservation(sys::state const& state, dcon::province_id pid, int32_t lt) {
	auto const sid = state.world.province_get_state_membership(pid);
	auto const mid = state.world.state_instance_get_market_from_local_market(sid);
	auto const pt = reservation_pop_type(state, lt);
	auto const costs = state.world.market_get_life_needs_costs(mid, pt)
		+ state.world.market_get_everyday_needs_costs(mid, pt);
	// labor price is quoted per 1/S worker (see the base-wage conversion in economy.cpp),
	// so the reservation has to be converted twice to be comparable with the price.
	auto const scaling = state.defines.alice_needs_scaling_factor;
	auto const reservation = scaling > 0.f ? costs / scaling / scaling : 0.f;
	return std::isfinite(reservation) ? reservation : 0.f;
}

static float labor_participation(sys::state const& state, dcon::province_id pid, int32_t lt) {
	auto const reservation = labor_reservation(state, pid, lt);
	auto const wage = state.world.province_get_labor_price(pid, lt);
	if(!(reservation > 0.f) || !std::isfinite(wage))
		return 1.f;
	return std::clamp(wage / reservation, 0.f, 1.f);
}

static void dump_labor_reservation_trace(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_labor_reservation || ymd.day != 1)
		return;
	if(!labor_reservation_file_init) {
		labor_reservation_file_init = true;
		auto const path = std::getenv("ALICE_LABOR_TRACE_FILE");
		if(path) {
			labor_reservation_file = fopen(path, "w");
			if(labor_reservation_file)
				fprintf(labor_reservation_file, "date,province,labor_type,wage,reservation,participation,supply,effective_supply,demand,satisfaction,sold,needs_scaling\n");
		}
	}
	if(!labor_reservation_file)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	if(last_labor_trace_date == datebuf)
		return;
	last_labor_trace_date = datebuf;
	province::for_each_land_province(state, [&](dcon::province_id pid) {
		for(int32_t lt = 0; lt < labor::total; ++lt) {
			auto const wage = state.world.province_get_labor_price(pid, lt);
			auto const reservation = labor_reservation(state, pid, lt);
			auto const participation = labor_participation(state, pid, lt);
			auto const supply = state.world.province_get_labor_supply(pid, lt);
			auto const effective_supply = supply * (reservation_wage ? participation : 1.f);
			auto const demand = state.world.province_get_labor_demand(pid, lt);
			auto const satisfaction = demand > 0.f ? std::min(1.f, effective_supply / demand) : 1.f;
			auto const sold = effective_supply > 0.f ? std::min(1.f, demand / effective_supply) * (reservation_wage ? participation : 1.f) : 1.f;
			fprintf(labor_reservation_file, "%s,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
				datebuf, pid.index(), lt, double(wage), double(reservation), double(participation),
				double(supply), double(effective_supply), double(demand), double(satisfaction), double(sold),
				double(state.defines.alice_needs_scaling_factor));
		}
	});
	fflush(labor_reservation_file);
}

static void init_grain_commodity(sys::state& state) {
	if(grain_commodity_init)
		return;
	grain_commodity_init = true;
	state.world.for_each_commodity([&](dcon::commodity_id c) {
		if(grain_commodity || c == economy::money)
			return;
		auto const name = text::produce_simple_string(state, state.world.commodity_get_name(c));
		std::string lower = name;
		std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
		if(lower.find("grain") != std::string::npos)
			grain_commodity = c;
	});
}

static void dump_market_flow_trace(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_market_flow || ymd.day != 1)
		return;
	if(!market_flow_file_init) {
		market_flow_file_init = true;
		auto const path = std::getenv("ALICE_MARKET_FLOW_FILE");
		if(path) {
			market_flow_file = fopen(path, "w");
			if(market_flow_file)
			fprintf(market_flow_file, "date,market,owner_index,money_before,money_after,delta,sales,buyer_payment,purchases,exports,imports,investments,unused_dividends,dividends,reinvest,debt,ship_build,ship_maint,refund,arb_pos,arb_neg,payout,residual\n");
		}
	}
	if(!market_flow_file)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	auto const n = std::min(market_flow_snap.size(), size_t(state.world.market_size()));
	for(size_t i = 0; i < n; ++i) {
		auto const& f = market_flow_snap[i];
		auto const delta = f.money_after - f.money_before;
		// delta is measured before the seller payout pass-through; exclude payout from both sides
		// so residual is the actual closure error of the settlement identity.
		auto const market_receipts = economy::pops::buyer_escrow_enabled() ? f.buyer_payment : f.sales;
		auto const expected = f.arb_pos - f.arb_neg + f.exports + f.investments + f.unused_dividends + market_receipts
			+ f.refund - f.imports - f.purchases - f.dividends - f.ship_build - f.ship_maint;
		auto const residual = delta - expected;
		auto const m = dcon::market_id{dcon::market_id::value_base_t(i)};
		auto const zone = state.world.market_get_zone_from_local_market(m);
		auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
		fprintf(market_flow_file, "%s,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
			datebuf, int(i), owner.index(),
			double(f.money_before), double(f.money_after), double(delta), double(f.sales), double(f.buyer_payment), double(f.purchases),
			double(f.exports), double(f.imports), double(f.investments), double(f.unused_dividends), double(f.dividends),
			double(f.reinvest), double(f.debt), double(f.ship_build), double(f.ship_maint), double(f.refund),
			double(f.arb_pos), double(f.arb_neg), double(f.payout), double(residual));
	}
	fflush(market_flow_file);
	std::fill(market_flow_snap.begin(), market_flow_snap.end(), market_flow_snapshot{});
}

static void dump_buyer_ledger_trace(sys::state& state, sys::year_month_day const& ymd) {
	// Presimulation repeats the same date and would write hundreds of thousands of rows.
	if(!trace_buyer_ledger || is_presimulation_update() || ymd.day != 1)
		return;
	static FILE* buyer_ledger_file = nullptr;
	if(!buyer_ledger_file) {
		auto const path = std::getenv("ALICE_BUYER_LEDGER_FILE");
		if(path) {
			buyer_ledger_file = fopen(path, "w");
			if(buyer_ledger_file) {
				fprintf(buyer_ledger_file,
					"date,market,owner_index,sales,household_spend,total_value,bought_value,"
					"army_value,navy_value,gov_construction_value,gov_stockpile_value,"
					"private_construction_value,intermediate_value,trade_value,untagged_value,"
					"cleared_qty,cleared_value,category_sum_value,residual_value,over_tagged_qty,"
					"total_qty,tagged_qty\n");
			}
		}
	}
	if(!buyer_ledger_file)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	state.world.for_each_market([&](dcon::market_id m) {
		auto const zone = state.world.market_get_zone_from_local_market(m);
		auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
		double total_value = 0.0;
		double bought_value = 0.0;
		double army_value = 0.0;
		double navy_value = 0.0;
		double gov_construction_value = 0.0;
		double gov_stockpile_value = 0.0;
		double private_construction_value = 0.0;
		double intermediate_value = 0.0;
		double trade_value = 0.0;
		double untagged_value = 0.0;
		double cleared_qty = 0.0;
		double cleared_value = 0.0;
		double category_sum_value = 0.0;
		double residual_value = 0.0;
		double over_tagged_qty = 0.0;
		double total_qty = 0.0;
		double tagged_qty = 0.0;
		auto const private_scale = owner
			? double(state.world.nation_get_private_investment_effective_fraction(owner)) : 1.0;
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			if(c == economy::money)
				return;
			auto const price = double(state.world.market_get_price(m, c));
			auto const probability = double(state.world.market_get_actual_probability_to_buy(m, c));
			if(!std::isfinite(price) || !std::isfinite(probability) || price <= 0.0 || probability <= 0.0)
				return;
			auto const demand = double(state.world.market_get_demand(m, c));
			if(!std::isfinite(demand) || demand <= 0.0)
				return;
			auto const army = double(state.world.market_get_army_demand(m, c));
			auto const navy = double(state.world.market_get_navy_demand(m, c));
			auto const gov_construction = double(state.world.market_get_government_construction_demand(m, c));
			auto const gov_stockpile = double(state.world.market_get_government_stockpile_demand(m, c));
			auto const private_construction = double(state.world.market_get_private_construction_demand(m, c)) * private_scale;
			auto const intermediate = double(state.world.market_get_intermediate_demand(m, c));
			auto const trade = double(economy::trade_demand(state, m, c));
			auto const tagged = army + navy + gov_construction + gov_stockpile + private_construction + intermediate + trade;
			auto const untagged = std::max(0.0, demand - tagged);
			auto const over_tagged = std::max(0.0, tagged - demand);
			auto const cleared = double(state.world.market_get_consumption(m, c));
			auto const cleared_share = demand > 0.0 ? cleared / demand : 0.0;
			total_qty += demand;
			tagged_qty += std::min(demand, tagged);
			total_value += demand * price;
			cleared_qty += cleared;
			cleared_value += cleared * price;
			bought_value += demand * price * probability;
			army_value += army * price * cleared_share;
			navy_value += navy * price * cleared_share;
			gov_construction_value += gov_construction * price * cleared_share;
			gov_stockpile_value += gov_stockpile * price * cleared_share;
			private_construction_value += private_construction * price * cleared_share;
			intermediate_value += intermediate * price * cleared_share;
			trade_value += trade * price * cleared_share;
			untagged_value += untagged * price * cleared_share;
			over_tagged_qty += over_tagged;
		});
		category_sum_value = untagged_value + army_value + navy_value + gov_construction_value
			+ gov_stockpile_value + private_construction_value + intermediate_value + trade_value;
		residual_value = cleared_value - category_sum_value;
		fprintf(buyer_ledger_file,
			"%s,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
			datebuf, int(m.index()), owner.index(),
			double(state.world.market_get_sales(m)),
			double(economy::pops::market_consumption_spending(m)),
			total_value, bought_value,
			army_value, navy_value, gov_construction_value, gov_stockpile_value,
			private_construction_value, intermediate_value, trade_value, untagged_value,
			cleared_qty, cleared_value, category_sum_value, residual_value, over_tagged_qty,
			total_qty, tagged_qty);
	});
	fflush(buyer_ledger_file);
}

// LOCAL TRACE (ALICE_TRACE_ECON_SHADOWPAY=1): one row per market/commodity for registered and
// cleared buyer demand, plus one row per market for the observed cash-side fields. This is the S1
// audit: registration is not treated as payment, and the two scopes are kept separate.
static void dump_econ_shadowpay(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_econ_shadowpay || is_presimulation_update() || ymd.day != 1)
		return;
	static FILE* shadowpay_file = nullptr;
	static FILE* shadowpay_market_file = nullptr;
	static bool initialized = false;
	if(!initialized) {
		initialized = true;
		if(auto const path = std::getenv("ALICE_SHADOWPAY_FILE"); path) {
			shadowpay_file = fopen(path, "w");
			if(shadowpay_file) {
				fprintf(shadowpay_file,
					"date,market,owner_index,good,good_id,price,demand_qty,household_qty,"
					"army_qty,navy_qty,gov_construction_qty,gov_stockpile_qty,"
					"private_construction_qty,intermediate_qty,trade_qty,untagged_qty,"
					"over_tagged_qty,registered_value,cleared_qty,cleared_value,bought_qty,"
					"bought_value,actual_probability_to_buy,actual_probability_to_sell\n");
			}
		}
		if(auto const path = std::getenv("ALICE_SHADOWPAY_MARKET_FILE"); path) {
			shadowpay_market_file = fopen(path, "w");
			if(shadowpay_market_file) {
				fprintf(shadowpay_market_file,
					"date,market,owner_index,sales,household_cash,buyer_payment,purchases,"
					"import_spending,export_cut,market_money,total_earn,total_paid,"
					"demand_qty,cleared_qty,demand_value,cleared_value,household_value,"
					"army_value,navy_value,gov_construction_value,gov_stockpile_value,"
					"private_construction_value,intermediate_value,trade_value,untagged_value,"
					"category_sum_value,residual_value,over_tagged_qty,buyer_escrow,seller_payout,"
					"owner_treasury,owner_spending_level,owner_base_budget\n");
			}
		}
	}
	if(!shadowpay_file && !shadowpay_market_file)
		return;

	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	state.world.for_each_market([&](dcon::market_id m) {
		auto const sid = state.world.market_get_zone_from_local_market(m);
		auto const owner = state.world.state_instance_get_nation_from_state_ownership(sid);
		auto const private_scale = owner
			? double(state.world.nation_get_private_investment_effective_fraction(owner)) : 1.0;
		double market_demand_qty = 0.0;
		double market_cleared_qty = 0.0;
		double market_demand_value = 0.0;
		double market_cleared_value = 0.0;
		double household_value = 0.0;
		double army_value = 0.0;
		double navy_value = 0.0;
		double gov_construction_value = 0.0;
		double gov_stockpile_value = 0.0;
		double private_construction_value = 0.0;
		double intermediate_value = 0.0;
		double trade_value = 0.0;
		double untagged_value = 0.0;
		double over_tagged_qty = 0.0;

		state.world.for_each_commodity([&](dcon::commodity_id c) {
			if(c == economy::money)
				return;
			auto const price = double(state.world.market_get_price(m, c));
			auto const demand = double(state.world.market_get_demand(m, c));
			auto const cleared = double(state.world.market_get_consumption(m, c));
			auto const probability = std::clamp(double(state.world.market_get_actual_probability_to_buy(m, c)), 0.0, 1.0);
			auto const sell_probability = std::clamp(double(state.world.market_get_actual_probability_to_sell(m, c)), 0.0, 1.0);
			if(!std::isfinite(price) || !std::isfinite(demand) || !std::isfinite(cleared)
				|| !std::isfinite(probability) || !std::isfinite(sell_probability))
				return;
			auto const household = double(economy::pops::household_demand_qty(m, c));
			auto const army = double(state.world.market_get_army_demand(m, c));
			auto const navy = double(state.world.market_get_navy_demand(m, c));
			auto const gov_construction = double(state.world.market_get_government_construction_demand(m, c));
			auto const gov_stockpile = double(state.world.market_get_government_stockpile_demand(m, c));
			auto const private_construction = double(state.world.market_get_private_construction_demand(m, c)) * private_scale;
			auto const intermediate = double(state.world.market_get_intermediate_demand(m, c));
			auto const trade = double(economy::trade_demand(state, m, c));
			auto const tagged = household + army + navy + gov_construction + gov_stockpile
				+ private_construction + intermediate + trade;
			auto const untagged = std::max(0.0, demand - tagged);
			auto const over_tagged = std::max(0.0, tagged - demand);
			auto const cleared_share = demand > 0.0 ? std::clamp(cleared / demand, 0.0, 1.0) : 0.0;
			auto const value = demand * price;
			market_demand_qty += demand;
			market_cleared_qty += cleared;
			market_demand_value += value;
			market_cleared_value += cleared * price;
			over_tagged_qty += over_tagged;
			household_value += household * price * cleared_share;
			army_value += army * price * cleared_share;
			navy_value += navy * price * cleared_share;
			gov_construction_value += gov_construction * price * cleared_share;
			gov_stockpile_value += gov_stockpile * price * cleared_share;
			private_construction_value += private_construction * price * cleared_share;
			intermediate_value += intermediate * price * cleared_share;
			trade_value += trade * price * cleared_share;
			untagged_value += untagged * price * cleared_share;

			if(shadowpay_file && (demand > 0.0 || tagged > 0.0)) {
				auto const good_name = text::produce_simple_string(state, state.world.commodity_get_name(c));
				fprintf(shadowpay_file,
					"%s,%d,%d,%s,%d,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,"
					"%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g\n",
					datebuf, int(m.index()), int(owner.index()), good_name.c_str(), int(c.index()),
					price, demand, household, army, navy, gov_construction, gov_stockpile,
					private_construction, intermediate, trade, untagged, over_tagged,
					value, cleared, cleared * price, demand * probability, cleared * price,
					probability, sell_probability);
			}
		});

		auto const category_sum_value = household_value + army_value + navy_value
			+ gov_construction_value + gov_stockpile_value + private_construction_value
			+ intermediate_value + trade_value + untagged_value;
		if(shadowpay_market_file) {
			fprintf(shadowpay_market_file,
				"%s,%d,%d,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,"
				"%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%d,%d,%.8g,%.8g,%.8g\n",
				datebuf, int(m.index()), int(owner.index()),
				double(state.world.market_get_sales(m)),
				double(economy::pops::market_consumption_spending(m)),
				economy::pops::buyer_escrow_enabled() ? double(economy::pops::market_consumption_spending(m)) : 0.0,
				double(state.world.market_get_purchases(m)),
				double(state.world.market_get_import_spending(m)),
				double(state.world.market_get_export_cut(m)),
				double(state.world.market_get_stockpile(m, economy::money)),
				double(state.world.market_get_total_earn(m)),
				double(state.world.market_get_total_paid(m)),
				market_demand_qty, market_cleared_qty, market_demand_value, market_cleared_value,
				household_value, army_value, navy_value, gov_construction_value, gov_stockpile_value,
				private_construction_value, intermediate_value, trade_value, untagged_value,
				category_sum_value, market_cleared_value - category_sum_value, over_tagged_qty,
				economy::pops::buyer_escrow_enabled() ? 1 : 0, seller_payout ? 1 : 0,
				owner ? double(state.world.nation_get_treasury(owner)) : 0.0,
				owner ? double(state.world.nation_get_spending_level(owner)) : 0.0,
				owner ? double(state.world.nation_get_last_base_budget(owner)) : 0.0);
		}
	});
	if(shadowpay_file)
		fflush(shadowpay_file);
	if(shadowpay_market_file)
		fflush(shadowpay_market_file);
}

// ===== LOCAL FORK (not upstream) =====
// LOCAL TRACE (ALICE_TRACE_GOV_CASH=1): write the S2 government cash audit. The budget file has
// one row per nation and the market file has one row per nation-market-commodity. Both are monthly
// snapshots of the current day; no cumulative quantities are mixed across days.
static void dump_gov_cash(sys::state& state, sys::year_month_day const& ymd) {
	if(!gov_cash_trace_active() || ymd.day != 1)
		return;
	ensure_gov_cash_trace_size(state);
	if(!gov_cash_files_init) {
		gov_cash_files_init = true;
		if(auto const path = std::getenv("ALICE_GOV_CASH_FILE"); path) {
			gov_cash_file = fopen(path, "w");
			if(gov_cash_file) {
				fprintf(gov_cash_file,
					"date,nation,market,market_owner,controller,good,good_id,price,spending_scale,"
					"sat,army_demand_qty,navy_demand_qty,construction_demand_qty,stockpile_demand_qty,"
					"total_demand_qty,registered_value,army_bought_qty,navy_bought_qty,"
					"construction_bought_qty,stockpile_bought_qty,total_bought_qty,"
					"stockpile_added_qty,stockpile_added_value,refund_nominal,"
					"market_money_before_gov_stage,market_money_after_gov_stage,"
					"market_money_delta_gov_stage,seller_receipt_producers,"
					"seller_receipt_merchants,seller_receipt_total,purchase_value,"
					"unallocated_value,escrow_before,escrow_after,"
					"seller_batch_quantity,seller_batch_paid,seller_batch_unmatched\n");
			}
		}
		if(auto const path = std::getenv("ALICE_GOV_BUDGET_FILE"); path) {
			gov_budget_file = fopen(path, "w");
			if(gov_budget_file) {
				fprintf(gov_budget_file,
					"date,nation,base_budget,admin_est,army_est,navy_est,construction_est,"
					"stockpile_est,other_est,total_est,required_funding,additional_funding,"
					"spending_scale,budget_debit,treasury_after_interest,treasury_after_budget_debit,"
					"treasury_after_financing,treasury_before_admin_refund,admin_refund,"
					"refund_goods_nominal,refund_overseas_nominal,refund_total_nominal,refund_total_paid,"
					"treasury_after_refund,treasury_end_of_day,"
					"gov_demand_qty,gov_registered_value,gov_bought_qty,gov_bought_value,"
					"gov_stockpile_added_qty,gov_stockpile_added_value,"
					"market_money_delta_gov_stage,local_loan,national_bank,"
						"seller_receipt_producers,seller_receipt_merchants,seller_receipt_total,"
						"gov_purchase_value,gov_purchase_unallocated,gov_purchase_refund,"
						"gov_purchase_reserved,gov_purchase_batch_unmatched\n");
			}
		}
	}
	if(!gov_cash_file && !gov_budget_file)
		return;

	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);

	std::vector<double> nation_market_money_delta(size_t(state.world.nation_size()), 0.0);
	state.world.for_each_market([&](dcon::market_id m) {
		auto const sid = state.world.market_get_zone_from_local_market(m);
		auto const controller = state.world.state_instance_get_nation_from_state_control(sid);
		auto const index = size_t(m.index());
		if(!controller || index >= gov_market_money_before.size() || index >= gov_market_money_after.size())
			return;
		if(size_t(controller.index()) < nation_market_money_delta.size()) {
			nation_market_money_delta[size_t(controller.index())] += gov_market_money_after[index] - gov_market_money_before[index];
		}
	});

	if(gov_budget_file) {
		state.world.for_each_nation([&](dcon::nation_id n) {
			auto const index = size_t(n.index());
			if(index >= gov_budget_day.size() || !gov_budget_day[index].valid)
				return;
			auto const& b = gov_budget_day[index];
			fprintf(gov_budget_file,
				"%s,%d,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,"
				"%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,"
				"%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,"
					"%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,"
					"%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g\n",
				datebuf, int(n.index()), b.base_budget, b.admin_est, b.army_est, b.navy_est,
				b.construction_est, b.stockpile_est, b.other_est, b.total_est,
				b.required_funding, b.additional_funding, b.spending_scale, b.budget_debit,
				b.treasury_after_interest, b.treasury_after_budget_debit, b.treasury_after_financing,
				b.treasury_before_admin_refund, b.admin_refund, b.refund_goods_nominal,
				b.refund_overseas_nominal, b.refund_total_nominal, b.refund_total_paid,
				b.treasury_after_refund, double(state.world.nation_get_treasury(n)),
				b.demand_qty, b.registered_value,
				b.bought_qty, b.bought_value, b.stockpile_added_qty, b.stockpile_added_value,
				nation_market_money_delta[index], double(state.world.nation_get_local_loan(n)),
				double(state.world.nation_get_national_bank(n)),
				b.seller_receipt_producers, b.seller_receipt_merchants, b.seller_receipt_total,
					b.gov_purchase_value, b.gov_purchase_unallocated, b.gov_purchase_refund,
					b.gov_purchase_reserved, b.gov_purchase_batch_unmatched);
		});
	}

	if(gov_cash_file) {
		auto const commodity_count = size_t(state.world.commodity_size());
		state.world.for_each_market([&](dcon::market_id m) {
			auto const sid = state.world.market_get_zone_from_local_market(m);
			auto const owner = state.world.state_instance_get_nation_from_state_ownership(sid);
			auto const controller = state.world.state_instance_get_nation_from_state_control(sid);
			auto const market_index = size_t(m.index());
			for(uint32_t k = 1; k < commodity_count; ++k) {
				dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
				if(c == economy::money)
					continue;
				auto const index = market_index * commodity_count + size_t(c.index());
				if(index >= gov_market_good_day.size())
					continue;
				auto const& g = gov_market_good_day[index];
				if(!g.valid)
					continue;
				auto const good_name = text::produce_simple_string(state, state.world.commodity_get_name(c));
				auto const before = market_index < gov_market_money_before.size() ? gov_market_money_before[market_index] : 0.0;
				auto const after = market_index < gov_market_money_after.size() ? gov_market_money_after[market_index] : 0.0;
				fprintf(gov_cash_file,
					"%s,%d,%d,%d,%d,%s,%d,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,"
					"%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,"
					"%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g,%.10g\n",
					datebuf, int(g.nation_index), int(m.index()), int(owner.index()), int(controller.index()),
					good_name.c_str(), int(c.index()), g.price, g.spending_scale, g.sat,
					g.army_demand_qty, g.navy_demand_qty, g.construction_demand_qty,
					g.stockpile_demand_qty, g.total_demand_qty, g.registered_value,
					g.army_bought_qty, g.navy_bought_qty, g.construction_bought_qty,
					g.stockpile_bought_qty, g.total_bought_qty, g.stockpile_added_qty,
					g.stockpile_added_value, g.refund_nominal, before, after, after - before,
					g.seller_receipt_producers, g.seller_receipt_merchants, g.seller_receipt_total,
					g.purchase_value, g.unallocated_value, g.escrow_before, g.escrow_after,
					g.seller_batch_quantity, g.seller_batch_paid, g.seller_batch_unmatched);
			}
		});
	}
	if(gov_cash_file)
		fflush(gov_cash_file);
	if(gov_budget_file)
		fflush(gov_budget_file);
}

// LOCAL TRACE (ALICE_TRACE_PRIVATE_CONSTRUCTION=1): identify which goods and prices make up the
// private-construction demand value. Called after clear_market, so actual_probability_to_buy is the
// current day's clearing probability rather than the previous day's lagged value.
static void dump_private_construction_trace(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_private_construction || is_presimulation_update() || ymd.day != 1)
		return;
	static FILE* private_construction_file = nullptr;
	if(!private_construction_file) {
		auto const path = std::getenv("ALICE_PRIVATE_CONSTRUCTION_FILE");
		if(path) {
			private_construction_file = fopen(path, "w");
			if(private_construction_file)
				fprintf(private_construction_file, "date,market,owner_index,good,demand,price,actual_buy,actual_bought,value,bought_value,stockpile,supply\n");
		}
	}
	if(!private_construction_file)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	state.world.for_each_market([&](dcon::market_id m) {
		auto const zone = state.world.market_get_zone_from_local_market(m);
		auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			if(c == economy::money)
				return;
			auto const demand = double(state.world.market_get_private_construction_demand(m, c));
			auto const price = double(state.world.market_get_price(m, c));
			auto const probability = double(state.world.market_get_actual_probability_to_buy(m, c));
			if(!(demand > 0.0) || !std::isfinite(demand) || !(price > 0.0) || !std::isfinite(price) || !std::isfinite(probability))
				return;
			auto const bought = demand * probability;
			auto const good_name = text::produce_simple_string(state, state.world.commodity_get_name(c));
			fprintf(private_construction_file, "%s,%d,%d,%s,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
				datebuf, int(m.index()), owner.index(), good_name.c_str(),
				demand, price, probability, bought, demand * price, bought * price,
				double(state.world.market_get_stockpile(m, c)), double(state.world.market_get_supply(m, c)));
		});
	});
	fflush(private_construction_file);
}

// ===== LOCAL FORK (not upstream) =====
// LOCAL TRACE (ALICE_TRACE_TRADE_PROBE=1): read-only monthly snapshot of one commodity's trade
// routes and markets. It is called immediately after the route-volume update, so the route rows
// show the same prices, stockpiles and probabilities that the volume rule saw. Default off.
static bool const trace_trade_probe = []() {
	auto s = std::getenv("ALICE_TRACE_TRADE_PROBE");
	return s && std::atoi(s) != 0;
}();
static dcon::commodity_id trade_probe_good{};
static bool trade_probe_good_init = false;
static bool trade_probe_files_init = false;
static FILE* trade_probe_route_file = nullptr;
static FILE* trade_probe_market_file = nullptr;
static std::vector<float> trade_probe_prev_volume;
static bool trade_probe_prev_init = false;

static void dump_trade_probe_trace(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_trade_probe || is_presimulation_update() || ymd.day != 1)
		return;
	if(!trade_probe_good_init) {
		trade_probe_good_init = true;
		auto const wanted = std::string(std::getenv("ALICE_TRADE_PROBE_GOOD") ? std::getenv("ALICE_TRADE_PROBE_GOOD") : "Machine Parts");
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			if(!trade_probe_good && text::produce_simple_string(state, state.world.commodity_get_name(c)) == wanted)
				trade_probe_good = c;
		});
	}
	if(!trade_probe_good)
		return;
	if(!trade_probe_files_init) {
		trade_probe_files_init = true;
		auto const route_path = std::getenv("ALICE_TRADE_PROBE_ROUTE_FILE");
		auto const market_path = std::getenv("ALICE_TRADE_PROBE_MARKET_FILE");
		if(route_path) {
			trade_probe_route_file = fopen(route_path, "w");
			if(trade_probe_route_file)
				fprintf(trade_probe_route_file, "date,route,origin,target,owner,is_sea,distance_km,volume,prev_volume,volume_delta,origin_price,target_price,price_gap,origin_cost,target_price_over_cost,origin_stockpile,target_stockpile,origin_stockpile_sales,target_stockpile_sales,origin_supply,target_supply,origin_demand,target_demand,origin_expected_buy,target_expected_sell,transport_availability,transport_price,target_total_earn,target_import_budget_scale,route_forbidden\n");
		}
		if(market_path) {
			trade_probe_market_file = fopen(market_path, "w");
			if(trade_probe_market_file)
				fprintf(trade_probe_market_file, "date,market,owner_nation,price,cost,price_over_cost,stockpile,stockpile_sales,supply,demand,consumption,expected_buy,expected_sell,actual_buy,actual_sell,money,total_earn,import_budget_scale,naval_satisfaction,land_satisfaction,incoming_routes,outgoing_routes,incoming_volume,outgoing_volume,incoming_origin_stockpile,incoming_origin_offer\n");
		}
	}
	if(!trade_probe_route_file && !trade_probe_market_file)
		return;

	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	auto const route_count = state.world.trade_route_size();
	auto const market_count = state.world.market_size();
	std::vector<int32_t> incoming_routes(size_t(market_count), 0);
	std::vector<int32_t> outgoing_routes(size_t(market_count), 0);
	std::vector<double> incoming_volume(size_t(market_count), 0.0);
	std::vector<double> outgoing_volume(size_t(market_count), 0.0);
	std::vector<double> incoming_origin_stockpile(size_t(market_count), 0.0);
	std::vector<double> incoming_origin_offer(size_t(market_count), 0.0);

	if(!trade_probe_prev_init || trade_probe_prev_volume.size() != size_t(route_count)) {
		trade_probe_prev_volume.assign(size_t(route_count), 0.f);
		state.world.for_each_trade_route([&](dcon::trade_route_id route) {
			trade_probe_prev_volume[size_t(route.index())] = state.world.trade_route_get_volume(route, trade_probe_good);
		});
		trade_probe_prev_init = true;
	}

	state.world.for_each_trade_route([&](dcon::trade_route_id route) {
		auto const origin = state.world.trade_route_get_origin(route);
		auto const target = state.world.trade_route_get_target(route);
		if(!origin || !target)
			return;
		auto const owner = state.world.trade_route_get_owner(route);
		auto const origin_index = size_t(origin.index());
		auto const target_index = size_t(target.index());
		if(origin_index >= size_t(market_count) || target_index >= size_t(market_count))
			return;
		auto const volume = state.world.trade_route_get_volume(route, trade_probe_good);
		auto const origin_price = state.world.market_get_price(origin, trade_probe_good);
		auto const target_price = state.world.market_get_price(target, trade_probe_good);
		auto const origin_stockpile = state.world.market_get_stockpile(origin, trade_probe_good);
		auto const origin_offer = state.world.market_get_stockpile_sales(origin, trade_probe_good);
		++outgoing_routes[origin_index];
		++incoming_routes[target_index];
		outgoing_volume[origin_index] += double(volume);
		incoming_volume[target_index] += double(volume);
		incoming_origin_stockpile[target_index] += double(origin_stockpile);
		incoming_origin_offer[target_index] += double(origin_offer);
		if(trade_probe_route_file) {
			auto const is_sea = state.world.trade_route_get_is_sea_route(route);
			auto const transport_availability = is_sea
				? state.world.market_get_naval_transportation_demand_satisfaction(owner)
				: state.world.market_get_land_transportation_demand_satisfaction(owner);
			auto const transport_price = is_sea
				? state.world.market_get_naval_transportation_price(owner)
				: state.world.market_get_land_transportation_price(owner);
			auto const cost = state.world.commodity_get_cost(trade_probe_good);
			auto const previous = trade_probe_prev_volume[size_t(route.index())];
			fprintf(trade_probe_route_file,
				"%s,%d,%d,%d,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%d\n",
				datebuf, route.index(), origin.index(), target.index(), owner.id.index(), is_sea ? 1 : 0,
				double(state.world.trade_route_get_distance_km(route)), double(volume), double(previous), double(volume - previous),
				double(origin_price), double(target_price), double(target_price - origin_price), double(cost),
				double(cost > 0.f ? target_price / cost : 0.f), double(origin_stockpile),
				double(state.world.market_get_stockpile(target, trade_probe_good)), double(origin_offer),
				double(state.world.market_get_stockpile_sales(target, trade_probe_good)),
				double(state.world.market_get_supply(origin, trade_probe_good)),
				double(state.world.market_get_supply(target, trade_probe_good)),
				double(state.world.market_get_demand(origin, trade_probe_good)),
				double(state.world.market_get_demand(target, trade_probe_good)),
				double(state.world.market_get_expected_probability_to_buy(origin, trade_probe_good)),
				double(state.world.market_get_expected_probability_to_sell(target, trade_probe_good)),
				double(transport_availability), double(transport_price),
				double(state.world.market_get_total_earn(target)),
				double(state.world.market_get_trade_house_budget_import_scale(target)),
				state.world.trade_route_get_is_trade_forbidden(route) ? 1 : 0);
		}
	});

	if(trade_probe_market_file) {
		state.world.for_each_market([&](dcon::market_id market) {
			auto const zone = state.world.market_get_zone_from_local_market(market);
			auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
			auto const price = state.world.market_get_price(market, trade_probe_good);
			auto const cost = state.world.commodity_get_cost(trade_probe_good);
			auto const index = size_t(market.index());
			fprintf(trade_probe_market_file,
				"%s,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%d,%d,%.6g,%.6g,%.6g,%.6g\n",
				datebuf, market.index(), owner.index(), double(price), double(cost),
				double(cost > 0.f ? price / cost : 0.f),
				double(state.world.market_get_stockpile(market, trade_probe_good)),
				double(state.world.market_get_stockpile_sales(market, trade_probe_good)),
				double(state.world.market_get_supply(market, trade_probe_good)),
				double(state.world.market_get_demand(market, trade_probe_good)),
				double(state.world.market_get_consumption(market, trade_probe_good)),
				double(state.world.market_get_expected_probability_to_buy(market, trade_probe_good)),
				double(state.world.market_get_expected_probability_to_sell(market, trade_probe_good)),
				double(state.world.market_get_actual_probability_to_buy(market, trade_probe_good)),
				double(state.world.market_get_actual_probability_to_sell(market, trade_probe_good)),
				double(state.world.market_get_stockpile(market, economy::money)),
				double(state.world.market_get_total_earn(market)),
				double(state.world.market_get_trade_house_budget_import_scale(market)),
				double(state.world.market_get_naval_transportation_demand_satisfaction(market)),
				double(state.world.market_get_land_transportation_demand_satisfaction(market)),
				incoming_routes[index], outgoing_routes[index], incoming_volume[index], outgoing_volume[index],
				incoming_origin_stockpile[index], incoming_origin_offer[index]);
		});
	}

	if(trade_probe_route_file)
		fflush(trade_probe_route_file);
	if(trade_probe_market_file)
		fflush(trade_probe_market_file);
	state.world.for_each_trade_route([&](dcon::trade_route_id route) {
		if(size_t(route.index()) < trade_probe_prev_volume.size())
			trade_probe_prev_volume[size_t(route.index())] = state.world.trade_route_get_volume(route, trade_probe_good);
	});
}

static void dump_grain_trace(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_grain || ymd.day != 1)
		return;
	init_grain_commodity(state);
	if(!grain_commodity)
		return;
	if(!grain_trace_file_init) {
		grain_trace_file_init = true;
		auto const path = std::getenv("ALICE_GRAIN_TRACE_FILE");
		if(path) {
			grain_trace_file = fopen(path, "w");
			if(grain_trace_file)
				fprintf(grain_trace_file, "date,market,owner_index,price,agg_supply,agg_demand,supply,demand,stockpile,stockpile_sales,consumption,expected_buy,expected_sell,actual_buy,actual_sell,price_change\n");
		}
	}
	if(!grain_trace_file)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	state.world.for_each_market([&](dcon::market_id m) {
		auto const price = state.world.market_get_price(m, grain_commodity);
		auto const agg_supply = state.world.market_get_aggregated_supply_history(m, grain_commodity);
		auto const agg_demand = state.world.market_get_aggregated_demand_history(m, grain_commodity);
		auto const price_change = price_properties::commodity::change<float>(price, agg_supply, agg_demand);
		auto const zone = state.world.market_get_zone_from_local_market(m);
		auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
		fprintf(grain_trace_file, "%s,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
			datebuf, m.index(), owner.index(), double(price), double(agg_supply), double(agg_demand),
			double(state.world.market_get_supply(m, grain_commodity)), double(state.world.market_get_demand(m, grain_commodity)),
			double(state.world.market_get_stockpile(m, grain_commodity)), double(state.world.market_get_stockpile_sales(m, grain_commodity)),
			double(state.world.market_get_consumption(m, grain_commodity)),
			double(state.world.market_get_expected_probability_to_buy(m, grain_commodity)),
			double(state.world.market_get_expected_probability_to_sell(m, grain_commodity)),
			double(state.world.market_get_actual_probability_to_buy(m, grain_commodity)),
			double(state.world.market_get_actual_probability_to_sell(m, grain_commodity)),
			double(price_change));
	});
	fflush(grain_trace_file);
}

static void dump_grain_flow_trace(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_grain_flow || ymd.day != 1)
		return;
	init_grain_commodity(state);
	if(!grain_commodity)
		return;
	if(!grain_flow_file_init) {
		grain_flow_file_init = true;
		auto const path = std::getenv("ALICE_GRAIN_FLOW_FILE");
		if(path) {
			grain_flow_file = fopen(path, "w");
			if(grain_flow_file)
				fprintf(grain_flow_file, "date,market,owner_index,price,rgo,guild,factory,supply,stockpile,stockpile_sales,demand,consumption,exports,imports,stockpile_target_demand,factory_grain_qty,pop_demand_residual,stockpile_change,expected_buy,expected_sell,actual_buy,actual_sell\n");
		}
	}
	if(!grain_flow_file)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	if(last_grain_flow_date == datebuf)
		return;
	last_grain_flow_date = datebuf;
	auto const grain = grain_commodity;
	state.world.for_each_market([&](dcon::market_id m) {
		auto const sid = state.world.market_get_zone_from_local_market(m);
		if(!sid)
			return;
		auto const owner = state.world.state_instance_get_nation_from_state_ownership(sid);
		auto const b = explain_output(state, grain, sid);
		auto const price = state.world.market_get_price(m, grain);
		auto const stockpile = state.world.market_get_stockpile(m, grain);
		auto const demand = state.world.market_get_demand(m, grain);
		auto const stockpile_target = owner
			? government_stockpile_desired_commodity_amount(state, owner, grain) * stockpile_targets_demand_mult
			: 0.f;
		double factory_qty = 0.0;
		province::for_each_province_in_state_instance(state, sid, [&](dcon::province_id pid) {
			for(auto fl : state.world.province_get_factory_location(pid)) {
				auto const fac = fl.get_factory();
				auto const ftid = state.world.factory_get_building_type(fac);
				auto const& inputs = state.world.factory_type_get_inputs(ftid);
				double total_value = 0.0;
				double grain_value = 0.0;
				for(uint32_t j = 0; j < economy::commodity_set::set_size; ++j) {
					auto const cid = inputs.commodity_type[j];
					if(!cid)
						break;
					auto const value = double(inputs.commodity_amounts[j]) * double(state.world.market_get_price(m, cid));
					total_value += value;
					if(cid == grain)
						grain_value += value;
				}
				if(grain_value > 0.0 && total_value > 0.0)
					factory_qty += double(state.world.factory_get_input_cost(fac)) * grain_value / total_value / std::max(1e-12, double(price));
			}
		});
		auto const pop_residual = std::max(0.f, demand - float(factory_qty) - stockpile_target);
		auto const i = size_t(m.index());
		if(prev_grain_stockpile.size() < size_t(state.world.market_size()))
			prev_grain_stockpile.resize(size_t(state.world.market_size()), stockpile);
		auto const change = stockpile - prev_grain_stockpile[i];
		prev_grain_stockpile[i] = stockpile;
		fprintf(grain_flow_file, "%s,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
			datebuf, m.index(), owner.index(), double(price), double(b.rgo), double(b.guild), double(b.factories),
			double(state.world.market_get_supply(m, grain)), double(stockpile), double(state.world.market_get_stockpile_sales(m, grain)),
			double(demand), double(state.world.market_get_consumption(m, grain)), double(state.world.market_get_export(m, grain)),
			double(state.world.market_get_import(m, grain)), double(stockpile_target), factory_qty, double(pop_residual), double(change),
			double(state.world.market_get_expected_probability_to_buy(m, grain)), double(state.world.market_get_expected_probability_to_sell(m, grain)),
			double(state.world.market_get_actual_probability_to_buy(m, grain)), double(state.world.market_get_actual_probability_to_sell(m, grain)));
	});
	fflush(grain_flow_file);
}

static void dump_needs_calib_trace(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_needs_calib || ymd.day != 1)
		return;
	if(!needs_calib_init) {
		needs_calib_init = true;
		auto const path = std::getenv("ALICE_NEEDS_CALIB_FILE");
		if(path)
			needs_calib_file = fopen(path, "w");
		if(needs_calib_file)
			fprintf(needs_calib_file, "date,cid,good,need_life_full,need_other_full,need_life_weighted,demand,supply,rgo_output,factory_output,consumption,stockpile,price,cost\n");
	}
	if(!needs_calib_file)
		return;
	auto const n = state.world.commodity_size();
	std::vector<double> life_full(n, 0.0), other_full(n, 0.0), life_weighted(n, 0.0);
	auto const scaling = double(state.defines.alice_needs_scaling_factor);
	state.world.for_each_pop([&](dcon::pop_id p) {
		auto const pt = state.world.pop_get_poptype(p);
		auto const size = double(state.world.pop_get_size(p));
		auto const prov = state.world.pop_get_province_from_pop_location(p);
		auto const sid = state.world.province_get_state_membership(prov);
		auto const mid = state.world.state_instance_get_market_from_local_market(sid);
		if(!mid)
			return;
		auto const m = double(size) / scaling;
		for(uint32_t k = 1; k < n; ++k) {
			dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
			auto const lf = double(state.world.pop_type_get_life_needs(pt, c));
			auto const ev = double(state.world.pop_type_get_everyday_needs(pt, c));
			auto const lx = double(state.world.pop_type_get_luxury_needs(pt, c));
			if(lf == 0.0 && ev == 0.0 && lx == 0.0)
				continue;
			life_full[k] += m * lf;
			other_full[k] += m * (ev + lx);
			life_weighted[k] += m * lf * double(state.world.market_get_life_needs_weights(mid, c));
		}
	});
	std::vector<double> demand(n, 0.0), supply(n, 0.0), consumption(n, 0.0), stockpile(n, 0.0), price(n, 0.0);
	state.world.for_each_market([&](dcon::market_id mk) {
		for(uint32_t k = 1; k < n; ++k) {
			dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
			demand[k] += double(state.world.market_get_demand(mk, c));
			supply[k] += double(state.world.market_get_supply(mk, c));
			consumption[k] += double(state.world.market_get_consumption(mk, c));
			stockpile[k] += double(state.world.market_get_stockpile(mk, c));
			price[k] += double(state.world.market_get_price(mk, c));
		}
	});
	std::vector<double> rgo(n, 0.0), fac(n, 0.0);
	state.world.for_each_province([&](dcon::province_id p) {
		for(uint32_t k = 1; k < n; ++k) {
			dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
			rgo[k] += double(state.world.province_get_rgo_output(p, c));
		}
	});
	state.world.for_each_factory([&](dcon::factory_id f) {
		auto const ftid = state.world.factory_get_building_type(f);
		auto const c = state.world.factory_type_get_output(ftid);
		if(c)
			fac[c.id.index()] += double(state.world.factory_get_output(f));
	});
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	auto const market_count = double(state.world.market_size());
	state.world.for_each_commodity([&](dcon::commodity_id c) {
		if(c.index() == 0)
			return;
		auto const cost = double(state.world.commodity_get_cost(c));
		auto const avg_price = market_count > 0.0 ? price[c.index()] / market_count : 0.0;
		fprintf(needs_calib_file, "%s,%u,%s,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
			datebuf, unsigned(c.index()), text::produce_simple_string(state, state.world.commodity_get_name(c)).c_str(),
			life_full[c.index()], other_full[c.index()], life_weighted[c.index()],
			demand[c.index()], supply[c.index()], rgo[c.index()], fac[c.index()],
			consumption[c.index()], stockpile[c.index()], avg_price, cost);
	});
	fflush(needs_calib_file);
}

static void dump_joint_clear_probe(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_joint_clear || ymd.day != 1)
		return;
	init_joint_clear_goods(state);
	if(joint_clear_goods.empty())
		return;
	if(!joint_clear_file_init) {
		joint_clear_file_init = true;
		auto const path = std::getenv("ALICE_JOINT_CLEAR_FILE");
		if(path) {
			joint_clear_file = fopen(path, "w");
			if(joint_clear_file)
				fprintf(joint_clear_file, "date,market,owner_index,good,base_demand,stock,target_stock,supply,supply_available,p_star,p_star_over_cost,q_star,current_price,current_demand,current_consumption,base_need\n");
		}
	}
	if(!joint_clear_file)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	if(last_joint_clear_date == datebuf)
		return;
	last_joint_clear_date = datebuf;
	auto const stock_days = 30.f;
	auto const adjust_days = 365.f;
	for(auto const c : joint_clear_goods) {
		auto const cost = state.world.commodity_get_cost(c);
		auto const good_name = text::produce_simple_string(state, state.world.commodity_get_name(c));
		state.world.for_each_market([&](dcon::market_id m) {
			double base_demand = 0.0;
			state.world.for_each_pop_type([&](dcon::pop_type_id pt) {
				auto const scale_life = double(state.world.market_get_life_needs_scale(m, pt));
				auto const scale_everyday = double(state.world.market_get_everyday_needs_scale(m, pt));
				auto const scale_luxury = double(state.world.market_get_luxury_needs_scale(m, pt));
				base_demand += scale_life * double(state.world.pop_type_get_life_needs(pt, c)) * double(state.defines.alice_lf_needs_scale)
					+ scale_everyday * double(state.world.pop_type_get_everyday_needs(pt, c)) * double(state.defines.alice_ev_needs_scale)
					+ scale_luxury * double(state.world.pop_type_get_luxury_needs(pt, c)) * double(state.defines.alice_lx_needs_scale);
			});
			auto const base_need = base_demand;
			auto const current_demand = double(state.world.market_get_demand(m, c));
			// LOCAL EXPERIMENT: the prior is the larger of the needs-based demand and the
			// demand the engine currently registers. A pure needs prior is too small for goods
			// whose demand is mostly everyday/luxury or whose need weights have collapsed.
			base_demand = std::max(base_need, current_demand);
			if(!(base_demand > 0.0) || !std::isfinite(base_demand))
				return;
			auto const stock = double(state.world.market_get_stockpile(m, c));
			auto const supply = double(state.world.market_get_supply(m, c));
			auto const target_stock = base_demand * double(stock_days);
			auto const supply_available = std::max(0.0, supply + (stock - target_stock) / double(adjust_days));
			if(!(supply_available > 0.0) || !std::isfinite(supply_available))
				return;
			auto const p_star = double(cost) * base_demand / supply_available;
			auto const zone = state.world.market_get_zone_from_local_market(m);
			auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
			fprintf(joint_clear_file, "%s,%d,%d,%s,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
				datebuf, int(m.index()), int(owner.index()), good_name.c_str(),
				base_demand, stock, target_stock, supply, supply_available, p_star,
				p_star / std::max(1e-12, double(cost)), supply_available,
				double(state.world.market_get_price(m, c)), current_demand, double(state.world.market_get_consumption(m, c)),
				base_need);
		});
	}
	fflush(joint_clear_file);
}

static void dump_price_decomp_trace(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_price_decomp || ymd.day != 1)
		return;
	init_price_decomp_goods(state);
	if(price_decomp_goods.empty())
		return;
	if(!price_decomp_file_init) {
		price_decomp_file_init = true;
		auto const path = std::getenv("ALICE_PRICE_DECOMP_FILE");
		if(path) {
			price_decomp_file = fopen(path, "w");
			if(price_decomp_file)
				fprintf(price_decomp_file, "date,market,owner_index,good,price,base_cost,price_over_cost,confidence,agg_supply,agg_demand,supply,demand,stockpile,stockpile_sales,consumption,expected_buy,expected_sell,actual_buy,actual_sell,life_weight,everyday_weight,luxury_weight,price_change,at_floor\n");
		}
	}
	if(!price_decomp_file)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	if(last_price_decomp_date == datebuf)
		return;
	last_price_decomp_date = datebuf;
	for(auto const c : price_decomp_goods) {
		auto const base_cost = state.world.commodity_get_cost(c);
		auto const good_name = text::produce_simple_string(state, state.world.commodity_get_name(c));
		state.world.for_each_market([&](dcon::market_id m) {
			auto const price = state.world.market_get_price(m, c);
			auto const agg_supply = state.world.market_get_aggregated_supply_history(m, c);
			auto const agg_demand = state.world.market_get_aggregated_demand_history(m, c);
			auto const change = price_properties::commodity::change<float>(price, agg_supply, agg_demand);
			auto const zone = state.world.market_get_zone_from_local_market(m);
			auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
			auto const at_floor = price < 1e-9f ? 1 : 0;
			fprintf(price_decomp_file, "%s,%d,%d,%s,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%d\n",
				datebuf, int(m.index()), int(owner.index()), good_name.c_str(),
				double(price), double(base_cost), double(price / std::max(1e-12f, base_cost)),
				double(state.world.market_get_price_confidence(m, c)), double(agg_supply), double(agg_demand),
				double(state.world.market_get_supply(m, c)), double(state.world.market_get_demand(m, c)),
				double(state.world.market_get_stockpile(m, c)), double(state.world.market_get_stockpile_sales(m, c)),
				double(state.world.market_get_consumption(m, c)),
				double(state.world.market_get_expected_probability_to_buy(m, c)), double(state.world.market_get_expected_probability_to_sell(m, c)),
				double(state.world.market_get_actual_probability_to_buy(m, c)), double(state.world.market_get_actual_probability_to_sell(m, c)),
				double(state.world.market_get_life_needs_weights(m, c)), double(state.world.market_get_everyday_needs_weights(m, c)), double(state.world.market_get_luxury_needs_weights(m, c)),
				double(change), at_floor);
		});
	}
	fflush(price_decomp_file);
}

static void dump_pop_demand_probe(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_pop_demand)
		return;
	auto const probe = std::getenv("ALICE_DEMAND_PROBE_DATE");
	if(!probe)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	if(std::string(probe) != datebuf)
		return;
	if(last_pop_demand_date == datebuf)
		return;
	last_pop_demand_date = datebuf;
	init_grain_commodity(state);
	if(!grain_commodity)
		return;
	if(!pop_demand_file_init) {
		pop_demand_file_init = true;
		auto const path = std::getenv("ALICE_POP_DEMAND_FILE");
		if(path) {
			pop_demand_file = fopen(path, "w");
			if(pop_demand_file)
				fprintf(pop_demand_file, "date,market,owner_index,pop_type,strata,budget,grain_share,grain_q,market_stock,market_demand,market_consumption,grain_price\n");
		}
	}
	if(!pop_demand_file)
		return;
	auto const grain = grain_commodity;
	state.world.for_each_market([&](dcon::market_id m) {
		auto const zone = state.world.market_get_zone_from_local_market(m);
		auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
		auto const stock = state.world.market_get_stockpile(m, grain);
		auto const demand = state.world.market_get_demand(m, grain);
		auto const consumption = state.world.market_get_consumption(m, grain);
		auto const grain_price = state.world.market_get_price(m, grain) + 0.000000001f;
		state.world.for_each_pop_type([&](dcon::pop_type_id pt) {
			auto const budget = double(economy::pops::market_poptype_life_budget(m, pt));
			if(!(budget > 0.0) || !std::isfinite(budget))
				return;
			double sum = 0.0;
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const gamma = double(state.world.pop_type_get_life_needs(pt, c));
				if(gamma <= 0.0)
					return;
				auto const p = double(state.world.market_get_price(m, c)) + 0.000000001;
				sum += gamma / p;
			});
			if(!(sum > 0.0) || !std::isfinite(sum))
				return;
			auto const gamma_grain = double(state.world.pop_type_get_life_needs(pt, grain));
			if(gamma_grain <= 0.0)
				return;
			auto const share = (gamma_grain / double(grain_price)) / sum;
			auto const q = share * budget / double(grain_price);
			auto const strata = state.world.pop_type_get_strata(pt);
			fprintf(pop_demand_file, "%s,%d,%d,%d,%d,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g\n",
				datebuf, int(m.index()), int(owner.index()), int(pt.index()), int(strata),
				budget, share, q, double(stock), double(demand), double(consumption), double(grain_price));
		});
	});
	fflush(pop_demand_file);
}

static void dump_rgo_subsistence_trace(sys::state& state, sys::year_month_day const& ymd) {
	if(!trace_rgo_subsistence || ymd.day != 1)
		return;
	init_grain_commodity(state);
	if(!grain_commodity)
		return;
	if(!rgo_subsistence_file_init) {
		rgo_subsistence_file_init = true;
		auto const path = std::getenv("ALICE_RGO_SUBSISTENCE_FILE");
		if(path) {
			rgo_subsistence_file = fopen(path, "w");
			if(rgo_subsistence_file)
				fprintf(rgo_subsistence_file, "date,province,market,owner_index,grain_rgo_output,grain_market_demand,rgo_workers,grain_total_need,grain_free_need,free_ratio_avg,subsistence_score,subsistence_employment\n");
		}
	}
	if(!rgo_subsistence_file)
		return;
	char datebuf[16];
	std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	if(last_rgo_subsistence_date == datebuf)
		return;
	last_rgo_subsistence_date = datebuf;
	auto const grain = grain_commodity;
	province::for_each_land_province(state, [&](dcon::province_id pid) {
		auto const sid = state.world.province_get_state_membership(pid);
		if(!sid)
			return;
		auto const mid = state.world.state_instance_get_market_from_local_market(sid);
		auto const owner = state.world.province_get_nation_from_province_ownership(pid);
		auto const rgo_output = state.world.province_get_rgo_output(pid, grain);
		auto const market_demand = state.world.market_get_demand(mid, grain);
		auto const total_pop = state.world.province_get_demographics(pid, demographics::total);
		auto const subsistence = state.world.province_get_subsistence_score(pid)
			* state.world.province_get_subsistence_employment(pid) / (total_pop + 1.f);
		auto const available = std::min(30.f, subsistence);
		auto const qol = available / 30.f;
		double workers = 0.0;
		double total_need = 0.0;
		double free_need = 0.0;
		double ratio_sum = 0.0;
		double ratio_weight = 0.0;
		state.world.province_for_each_pop_location(pid, [&](auto pl) {
			auto const pop = state.world.pop_location_get_pop(pl);
			auto const pt = state.world.pop_get_poptype(pop);
			if(!state.world.pop_type_get_is_paid_rgo_worker(pt))
				return;
			auto const size = state.world.pop_get_size(pop);
			auto const need = double(state.world.pop_type_get_life_needs(pt, grain)) * double(size)
				/ double(state.defines.alice_needs_scaling_factor);
			auto const demand_scale = double(state.world.pop_get_satisfaction(pop));
			auto const free_ratio = double(qol) / (1.0 + demand_scale);
			workers += double(size);
			total_need += need;
			free_need += need * free_ratio;
			ratio_sum += free_ratio * need;
			ratio_weight += need;
		});
		fprintf(rgo_subsistence_file, "%s,%d,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
			datebuf, pid.index(), mid.index(), owner.index(), double(rgo_output), double(market_demand),
			workers, total_need, free_need, ratio_weight > 0.0 ? ratio_sum / ratio_weight : 0.0,
			double(state.world.province_get_subsistence_score(pid)), double(state.world.province_get_subsistence_employment(pid)));
	});
	fflush(rgo_subsistence_file);
}

// LOCAL EXPERIMENT (ALICE_EXP_SELLER_PAYOUT): value-weighted producer shares per market and
// province, rebuilt once per month. Market sales revenue is paid to the province accounts that
// produced the goods; the same accounts then pay input costs and wages, so gross revenue is not
// double-counted with the old separate profit credit.
struct province_producer_share {
	dcon::province_id province{};
	float rgo = 0.f;
	float guild = 0.f;
	float factory = 0.f;
};
struct market_producer_share {
	std::vector<province_producer_share> provinces;
	float total = 0.f;
};
static std::vector<market_producer_share> seller_share_cache;
static int seller_share_cache_key = -1;

static void rebuild_seller_share_cache(sys::state& state, int key) {
	seller_share_cache.clear();
	seller_share_cache.resize(size_t(state.world.market_size()));
	state.world.for_each_market([&](dcon::market_id m) {
		auto const sid = state.world.market_get_zone_from_local_market(m);
		if(!sid)
			return;
		auto& entry = seller_share_cache[size_t(m.index())];
		province::for_each_province_in_state_instance(state, sid, [&](dcon::province_id pid) {
			province_producer_share ps;
			ps.province = pid;
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const b = explain_output(state, c, pid);
				auto const weight = state.world.market_get_price(m, c);
				ps.rgo += b.rgo * weight;
				ps.guild += b.guild * weight;
				ps.factory += b.factories * weight;
			});
			entry.total += ps.rgo + ps.guild + ps.factory;
			entry.provinces.push_back(ps);
		});
	});
	seller_share_cache_key = key;
}

static float pay_market_producers(sys::state& state, dcon::market_id m, float amount) {
	if(!(amount > 0.f) || !std::isfinite(amount) || size_t(m.index()) >= seller_share_cache.size())
		return 0.f;
	auto const& entry = seller_share_cache[size_t(m.index())];
	if(!(entry.total > 0.f) || !std::isfinite(entry.total))
		return 0.f;
	auto const money = state.world.market_get_stockpile(m, economy::money);
	if(!std::isfinite(money) || money < amount)
		return 0.f;
	state.world.market_set_stockpile(m, economy::money, money - amount);
	for(auto const& ps : entry.provinces) {
		auto const own = ps.rgo + ps.guild + ps.factory;
		if(!(own > 0.f) || !std::isfinite(own))
			continue;
		auto const share = amount * own / entry.total;
		if(!std::isfinite(share))
			continue;
		if(ps.rgo > 0.f)
			state.world.province_set_rgo_bank(ps.province, state.world.province_get_rgo_bank(ps.province) + share * ps.rgo / own);
		if(ps.guild > 0.f)
			state.world.province_set_artisan_bank(ps.province, state.world.province_get_artisan_bank(ps.province) + share * ps.guild / own);
		if(ps.factory > 0.f)
			state.world.province_set_factory_bank(ps.province, state.world.province_get_factory_bank(ps.province) + share * ps.factory / own);
	}
	return amount;
}

// The government goods bill is part of the treasury debit. Keep that part in a same-day escrow
// until the actual cleared quantity and its sellers are known, then refund the unused remainder.
static std::vector<double> gov_purchase_escrow;

double government_purchase_escrow_total() {
	double total = 0.0;
	if(!gov_purchase_settlement)
		return total;
	for(auto const value : gov_purchase_escrow) {
		if(std::isfinite(value))
			total += value;
	}
	return total;
}

static float credit_market_merchant(sys::state& state, dcon::market_id m, float amount) {
	if(!(amount > 0.f) || !std::isfinite(amount))
		return 0.f;
	auto const money = state.world.market_get_stockpile(m, economy::money);
	auto const next = money + amount;
	if(!std::isfinite(money) || !std::isfinite(next))
		return 0.f;
	state.world.market_set_stockpile(m, economy::money, next);
	return amount;
}

struct seller_settlement_result {
	double producer_receipt = 0.0;
	double merchant_receipt = 0.0;
	double batch_quantity = 0.0;
	double paid = 0.0;
	double unmatched = 0.0;
};

static double credit_seller_supply_batch(sys::state& state, dcon::market_id market, seller_supply_batch const& batch, double amount) {
	if(!(amount > 0.0) || !std::isfinite(amount))
		return 0.0;
	if(batch.reason == economy_reason::stockpile)
		return double(credit_market_merchant(state, market, float(amount)));
	if(!batch.province)
		return 0.0;
	auto credit_bank = [&](float current) -> double {
		auto const next = current + float(amount);
		return std::isfinite(next) ? amount : 0.0;
	};
	if(batch.reason == economy_reason::rgo) {
		auto const current = state.world.province_get_rgo_bank(batch.province);
		auto const credited = credit_bank(current);
		if(credited <= 0.0)
			return 0.0;
		state.world.province_set_rgo_bank(batch.province, current + float(amount));
		return credited;
	}
	if(batch.reason == economy_reason::artisan) {
		auto const current = state.world.province_get_artisan_bank(batch.province);
		auto const credited = credit_bank(current);
		if(credited <= 0.0)
			return 0.0;
		state.world.province_set_artisan_bank(batch.province, current + float(amount));
		return credited;
	}
	if(batch.reason == economy_reason::factory) {
		auto const current = state.world.province_get_factory_bank(batch.province);
		auto const credited = credit_bank(current);
		if(credited <= 0.0)
			return 0.0;
		state.world.province_set_factory_bank(batch.province, current + float(amount));
		return credited;
	}
	return 0.0;
}

static seller_settlement_result settle_seller_supply_batches_internal(
	sys::state& state,
	dcon::market_id market,
	dcon::commodity_id commodity,
	double payment,
	bool prorate_to_market_supply
) {
	seller_settlement_result result;
	if(!(payment > 0.0) || !std::isfinite(payment))
		return result;
	auto market_supply = 0.0;
	if(prorate_to_market_supply) {
		market_supply = double(std::max(0.f, state.world.market_get_supply(market, commodity)));
		if(!(market_supply > 0.0) || !std::isfinite(market_supply)) {
			result.unmatched = payment;
			return result;
		}
	}
	auto const* batches = market_good_supply_batches(state, market, commodity);
	if(!batches) {
		result.unmatched = payment;
		return result;
	}
	for(auto const& batch : *batches) {
		if(batch.quantity > 0.f && std::isfinite(batch.quantity))
			result.batch_quantity += double(batch.quantity);
	}
	auto const covered_quantity = prorate_to_market_supply
		? std::min(result.batch_quantity, market_supply)
		: result.batch_quantity;
	if(!(covered_quantity > 0.0) || !std::isfinite(covered_quantity)) {
		result.unmatched = payment;
		return result;
	}
	auto const allocatable = prorate_to_market_supply
		? payment * covered_quantity / market_supply
		: payment;
	double remaining = allocatable;
	for(auto const& batch : *batches) {
		if(!(batch.quantity > 0.f) || !std::isfinite(batch.quantity))
			continue;
		auto const value = std::min(remaining, allocatable * double(batch.quantity) / covered_quantity);
		auto const credited = credit_seller_supply_batch(state, market, batch, value);
		if(credited <= 0.0)
			continue;
		result.paid += credited;
		remaining = std::max(0.0, remaining - credited);
		if(batch.reason == economy_reason::stockpile)
			result.merchant_receipt += credited;
		else
			result.producer_receipt += credited;
	}
	result.unmatched = std::max(0.0, payment - result.paid);
	return result;
}

static seller_settlement_result settle_seller_supply_batches(
	sys::state& state,
	dcon::market_id market,
	dcon::commodity_id commodity,
	double payment
) {
	return settle_seller_supply_batches_internal(state, market, commodity, payment, true);
}

// LOCAL EXPERIMENT (ALICE_EXP_TRADE_ESCROW=1): an export payment is already the value of the
// shipped units, not a share of the origin market's total supply. Allocate the full payment
// across the registered seller batches instead of prorating it by covered/supply.
double settle_trade_seller_payment(
	sys::state& state,
	dcon::market_id market,
	dcon::commodity_id commodity,
	double payment,
	double& unmatched
) {
	auto const settlement = settle_seller_supply_batches_internal(
		state, market, commodity, payment, false);
	unmatched = settlement.unmatched;
	return settlement.paid;
}

static void trace_gov_settlement_good(
	sys::state& state,
	dcon::nation_id n,
	dcon::market_id m,
	dcon::commodity_id c,
	double payment,
	seller_settlement_result const& settlement,
	double escrow_before,
	double escrow_after
) {
	if(!gov_cash_trace_active())
		return;
	ensure_gov_cash_trace_size(state);
	auto const commodity_count = size_t(state.world.commodity_size());
	auto const index = size_t(m.index()) * commodity_count + size_t(c.index());
	if(index >= gov_market_good_day.size() || size_t(n.index()) >= gov_budget_day.size())
		return;
	auto& good = gov_market_good_day[index];
	good.seller_receipt_producers = settlement.producer_receipt;
	good.seller_receipt_merchants = settlement.merchant_receipt;
	good.seller_receipt_total = settlement.paid;
	good.purchase_value = payment;
	good.unallocated_value = settlement.unmatched;
	good.escrow_before = escrow_before;
	good.escrow_after = escrow_after;
	good.seller_batch_quantity = settlement.batch_quantity;
	good.seller_batch_paid = settlement.paid;
	good.seller_batch_unmatched = settlement.unmatched;
	auto& nation = gov_budget_day[size_t(n.index())];
	nation.seller_receipt_producers += settlement.producer_receipt;
	nation.seller_receipt_merchants += settlement.merchant_receipt;
	nation.seller_receipt_total += settlement.paid;
	nation.gov_purchase_value += payment;
	nation.gov_purchase_unallocated += settlement.unmatched;
	nation.gov_purchase_batch_unmatched += settlement.unmatched;
	nation.valid = true;
}

static std::vector<float> market_household_purchase_value;
static std::vector<float> market_commodity_household_purchase_value;
static std::vector<float> market_household_refund_ratio;
static std::vector<double> clearing_credit_by_nation;

static void settle_household_clearing(sys::state& state) {
	if(!household_clearing)
		return;
	auto const market_count = size_t(state.world.market_size());
	auto const commodity_count = size_t(state.world.commodity_size());
	if(market_household_purchase_value.size() != market_count)
		market_household_purchase_value.assign(market_count, 0.f);
	if(market_household_refund_ratio.size() != market_count)
		market_household_refund_ratio.assign(market_count, 0.f);
	if(household_batch_settlement) {
		auto const cells = market_count * commodity_count;
		if(market_commodity_household_purchase_value.size() != cells)
			market_commodity_household_purchase_value.assign(cells, 0.f);
	}

	double total_escrow = 0.0;
	double total_value = 0.0;
	double total_paid = 0.0;
	double total_refund = 0.0;
	double total_shortfall = 0.0;
	double total_unallocated = 0.0;
	double total_credit = 0.0;
	double total_batch_quantity = 0.0;
	double total_batch_paid = 0.0;
	double total_batch_unmatched = 0.0;
	state.world.for_each_market([&](dcon::market_id m) {
		auto const escrow = std::max(0.f, economy::pops::market_consumption_spending(m));
		if(household_batch_settlement && !clearing_credit && !is_presimulation_update()) {
			double household_value = 0.0;
			for(size_t k = 1; k < commodity_count; ++k) {
				auto const idx = size_t(m.index()) * commodity_count + k;
				if(idx < market_commodity_household_purchase_value.size()) {
					auto const value = market_commodity_household_purchase_value[idx];
					if(value > 0.f && std::isfinite(value))
						household_value += double(value);
				}
			}
			auto const household_actual = std::min(double(escrow), household_value);
			double remaining = household_actual;
			double market_paid = 0.0;
			double market_batch_quantity = 0.0;
			double market_batch_unmatched = 0.0;
			if(household_actual > 0.0 && household_value > 0.0) {
				auto const scale = household_actual / household_value;
				for(size_t k = 1; k < commodity_count && remaining > 0.0; ++k) {
					auto const idx = size_t(m.index()) * commodity_count + k;
					if(idx >= market_commodity_household_purchase_value.size())
						break;
					auto const value = market_commodity_household_purchase_value[idx];
					if(!(value > 0.f) || !std::isfinite(value))
						continue;
					auto const payment = std::min(remaining, double(value) * scale);
					if(!(payment > 0.0) || !std::isfinite(payment))
						continue;
					dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
					auto const settlement = settle_seller_supply_batches(state, m, c, payment);
					auto const paid = std::min(payment, settlement.paid);
					market_paid += paid;
					remaining = std::max(0.0, remaining - paid);
					market_batch_quantity += settlement.batch_quantity;
					market_batch_unmatched += settlement.unmatched;
				}
			}
			auto const refund = std::max(0.0, double(escrow) - market_paid);
			market_household_refund_ratio[size_t(m.index())] = escrow > 0.f ? float(refund / double(escrow)) : 0.f;
			if(refund > 0.0 && std::isfinite(refund)) {
				auto const market_money = state.world.market_get_stockpile(m, economy::money);
				auto const next = double(market_money) + refund;
				if(std::isfinite(next))
					state.world.market_set_stockpile(m, economy::money, float(next));
			}
			total_escrow += double(escrow);
			total_value += household_actual;
			total_paid += market_paid;
			total_refund += refund;
			total_shortfall += std::max(0.0, household_value - double(escrow));
			total_unallocated += std::max(0.0, household_actual - market_paid);
			total_batch_quantity += market_batch_quantity;
			total_batch_paid += market_paid;
			total_batch_unmatched += market_batch_unmatched;
			return;
		}
		auto const household_value = std::max(0.f, market_household_purchase_value[size_t(m.index())]);
		auto const sales_value = std::max(0.f, state.world.market_get_sales(m));
		auto const household_actual = std::min(escrow, household_value);
		auto const producer_pay = clearing_credit ? sales_value : household_actual;
		auto const credit = clearing_credit ? std::max(0.f, producer_pay - household_actual) : 0.f;
		auto funded_credit = credit;
		auto const refund = std::max(0.f, escrow - household_actual);
		auto const shortfall = std::max(0.f, household_value - escrow);
		market_household_refund_ratio[size_t(m.index())] = escrow > 0.f ? refund / escrow : 0.f;
		if(funded_credit > 0.f && std::isfinite(funded_credit)) {
			auto const sid = state.world.market_get_zone_from_local_market(m);
			auto const n = state.world.state_instance_get_nation_from_state_ownership(sid);
			if(n && std::isfinite(state.world.nation_get_national_bank(n))) {
				if(clearing_credit_by_nation.size() <= size_t(n.index()))
					clearing_credit_by_nation.resize(size_t(n.index()) + 1, 0.0);
				state.world.nation_set_national_bank(n, state.world.nation_get_national_bank(n) - funded_credit);
				clearing_credit_by_nation[size_t(n.index())] += double(funded_credit);
				total_credit += double(funded_credit);
			} else {
				funded_credit = 0.f;
			}
		}
		if((escrow > 0.f || funded_credit > 0.f) && std::isfinite(escrow) && std::isfinite(funded_credit)) {
			auto const market_money = state.world.market_get_stockpile(m, economy::money);
			state.world.market_set_stockpile(m, economy::money, market_money + escrow + funded_credit);
			auto const paid = pay_market_producers(state, m, producer_pay);
			total_paid += double(paid);
			total_unallocated += double(producer_pay - paid);
		}
		total_escrow += double(escrow);
		total_value += double(producer_pay);
		total_refund += double(refund);
		total_shortfall += double(shortfall);
	});
	if(trace_household_clearing) {
		auto const ymd = state.current_date.to_ymd(state.start_date);
		fprintf(stderr,
			"HOUSEHOLDCLEAR %04d-%02d-%02d escrow=%.6f cleared_value=%.6f producer_pay=%.6f "
			"credit=%.6f paid=%.6f refund=%.6f shortfall=%.6f unallocated=%.6f "
			"batch_quantity=%.6f batch_paid=%.6f batch_unmatched=%.6f\n",
			ymd.year, ymd.month, ymd.day, total_escrow, total_value + total_shortfall, total_value,
			total_credit, total_paid, total_refund, total_shortfall, total_unallocated,
			total_batch_quantity, total_batch_paid, total_batch_unmatched);
		fflush(stderr);
	}
}

static std::vector<double> factory_input_escrow;
static uint32_t factory_input_escrow_province_count = 0;
static uint32_t factory_input_escrow_commodity_count = 0;

static void ensure_factory_input_escrow_storage(sys::state const& state) {
	auto const provinces = state.world.province_size();
	auto const commodities = state.world.commodity_size();
	if(factory_input_escrow_province_count != provinces || factory_input_escrow_commodity_count != commodities) {
		factory_input_escrow_province_count = provinces;
		factory_input_escrow_commodity_count = commodities;
		factory_input_escrow.assign(size_t(provinces) * size_t(commodities), 0.0);
	}
}

double factory_input_escrow_total() {
	double total = 0.0;
	for(auto const value : factory_input_escrow) {
		if(std::isfinite(value))
			total += value;
	}
	return total;
}

static void record_factory_input_escrow(
	sys::state& state,
	dcon::province_id province,
	dcon::market_id market,
	dcon::factory_id factory,
	float input_cost
) {
	if(!factory_input_settlement_active() || is_presimulation_update())
		return;
	if(!(input_cost > 0.f) || !std::isfinite(input_cost))
		return;
	if(!province || !market)
		return;
	auto const commodity_count = size_t(state.world.commodity_size());
	auto const base = size_t(province.index()) * commodity_count;
	if(base + commodity_count > factory_input_escrow.size())
		return;
	auto const factory_type = state.world.factory_get_building_type(factory);
	auto const& inputs = state.world.factory_type_get_inputs(factory_type);
	double total_weight = 0.0;
	uint32_t valid_inputs = 0;
	for(uint32_t i = 0; i < economy::commodity_set::set_size; ++i) {
		auto const commodity = inputs.commodity_type[i];
		if(!commodity || commodity == economy::money)
			continue;
		++valid_inputs;
		auto const amount = double(std::max(0.f, inputs.commodity_amounts[i]));
		auto const price = double(std::max(0.f, state.world.market_get_price(market, commodity)));
		if(std::isfinite(amount) && std::isfinite(price))
			total_weight += amount * price;
	}
	if(valid_inputs == 0)
		return;
	for(uint32_t i = 0; i < economy::commodity_set::set_size; ++i) {
		auto const commodity = inputs.commodity_type[i];
		if(!commodity || commodity == economy::money)
			continue;
		auto const amount = double(std::max(0.f, inputs.commodity_amounts[i]));
		auto const price = double(std::max(0.f, state.world.market_get_price(market, commodity)));
		auto const weight = amount * price;
		auto const share = total_weight > 0.0 ? weight / total_weight : 1.0 / double(valid_inputs);
		if(!(share > 0.0) || !std::isfinite(share))
			continue;
		factory_input_escrow[base + size_t(commodity.index())] += double(input_cost) * share;
	}
}

static void settle_factory_inputs(sys::state& state) {
	if(!factory_input_settlement_active() || is_presimulation_update())
		return;
	ensure_factory_input_escrow_storage(state);
	auto const commodity_count = size_t(state.world.commodity_size());
	double total_escrow = 0.0;
	double total_cleared_value = 0.0;
	double total_payment = 0.0;
	double total_paid = 0.0;
	double total_refund = 0.0;
	double total_batch_quantity = 0.0;
	double total_unmatched = 0.0;
	state.world.for_each_market([&](dcon::market_id market) {
		auto const zone = state.world.market_get_zone_from_local_market(market);
		if(!zone)
			return;
		for(size_t k = 1; k < commodity_count; ++k) {
			dcon::commodity_id commodity{ dcon::commodity_id::value_base_t(k) };
			double escrow = 0.0;
			province::for_each_province_in_state_instance(state, zone, [&](dcon::province_id province) {
				auto const idx = size_t(province.index()) * commodity_count + k;
				if(idx < factory_input_escrow.size() && factory_input_escrow[idx] > 0.0 && std::isfinite(factory_input_escrow[idx]))
					escrow += factory_input_escrow[idx];
			});
			if(!(escrow > 0.0) || !std::isfinite(escrow))
				continue;
			auto const demand = double(std::max(0.f, state.world.market_get_intermediate_demand(market, commodity)));
			auto const probability = double(std::clamp(state.world.market_get_actual_probability_to_buy(market, commodity), 0.f, 1.f));
			auto const price = double(std::max(0.f, state.world.market_get_price(market, commodity)));
			auto const cleared_value = demand * probability * price;
			if(!std::isfinite(cleared_value))
				continue;
			auto const payment = std::min(escrow, std::max(0.0, cleared_value));
			seller_settlement_result settlement;
			if(payment > 0.0)
				settlement = settle_seller_supply_batches(state, market, commodity, payment);
			auto const paid = std::min(payment, settlement.paid);
			auto const refund = std::max(0.0, escrow - paid);
			double remaining_refund = refund;
			double remaining_escrow = escrow;
			province::for_each_province_in_state_instance(state, zone, [&](dcon::province_id province) {
				auto const idx = size_t(province.index()) * commodity_count + k;
				if(idx >= factory_input_escrow.size())
					return;
				auto const contribution = std::max(0.0, factory_input_escrow[idx]);
				factory_input_escrow[idx] = 0.0;
				if(!(contribution > 0.0) || !(remaining_escrow > 0.0) || !(remaining_refund > 0.0))
					return;
				auto const credit = remaining_refund * contribution / remaining_escrow;
				remaining_escrow = std::max(0.0, remaining_escrow - contribution);
				remaining_refund = std::max(0.0, remaining_refund - credit);
				auto const current = state.world.province_get_factory_bank(province);
				auto const next = double(current) + credit;
				if(std::isfinite(next))
					state.world.province_set_factory_bank(province, float(next));
			});
			total_escrow += escrow;
			total_cleared_value += cleared_value;
			total_payment += payment;
			total_paid += paid;
			total_refund += refund;
			total_batch_quantity += settlement.batch_quantity;
			total_unmatched += settlement.unmatched;
		}
	});
	if(trace_factory_input_settlement) {
		auto const ymd = state.current_date.to_ymd(state.start_date);
		fprintf(stderr,
			"FACTORYCLEAR %04d-%02d-%02d escrow=%.6f cleared_value=%.6f payment=%.6f paid=%.6f "
			"refund=%.6f batch_quantity=%.6f unmatched=%.6f\n",
			ymd.year, ymd.month, ymd.day, total_escrow, total_cleared_value, total_payment, total_paid,
			total_refund, total_batch_quantity, total_unmatched);
		fflush(stderr);
	}
}

dcon::province_id construction_get_location(const sys::state& state, dcon::province_land_construction_id con) {
		return state.world.pop_get_province_from_pop_location( state.world.province_land_construction_get_pop(con));
}
dcon::province_id construction_get_location(const sys::state& state, dcon::province_naval_construction_id con) {
	return state.world.province_naval_construction_get_province(con);
}
dcon::province_id construction_get_location(const sys::state& state, dcon::province_building_construction_id con) {
	return state.world.province_building_construction_get_province(con);
}
dcon::province_id construction_get_location(const sys::state& state, dcon::factory_construction_id con) {
	return state.world.factory_construction_get_province(con);
}

dcon::unit_type_id construction_get_type(const sys::state& state, dcon::province_land_construction_id con) {
	return state.world.province_land_construction_get_type(con);
}
dcon::unit_type_id construction_get_type(const sys::state& state, dcon::province_naval_construction_id con) {
	return state.world.province_naval_construction_get_type(con);
}
uint8_t construction_get_type(const sys::state& state, dcon::province_building_construction_id con) {
	return state.world.province_building_construction_get_type(con);
}
dcon::factory_type_id construction_get_type(const sys::state& state, dcon::factory_construction_id con) {
	return state.world.factory_construction_get_type(con);
}


dcon::nation_id construction_get_controller(const sys::state& state, dcon::province_land_construction_id con) {
	return state.world.province_land_construction_get_nation(con);
}
dcon::nation_id construction_get_controller(const sys::state& state, dcon::province_naval_construction_id con) {
	return state.world.province_naval_construction_get_nation(con);
}

dcon::nation_id construction_get_controller(const sys::state& state, dcon::province_building_construction_id con) {
	return state.world.province_building_construction_get_nation(con);
}
dcon::nation_id construction_get_controller(const sys::state& state, dcon::factory_construction_id con) {
	return state.world.factory_construction_get_nation(con);
}

dcon::commodity_id unit_commodity_get_base_commodity(const sys::state& state, dcon::unit_supply_commodity_id com_id) {
	return state.world.unit_supply_commodity_get_base_commodity(com_id);
}
dcon::commodity_id unit_commodity_get_base_commodity(const sys::state& state, dcon::unit_build_commodity_id com_id) {
	return state.world.unit_build_commodity_get_base_commodity(com_id);
}
dcon::commodity_id unit_commodity_get_base_commodity(const sys::state& state, dcon::unit_supply_and_build_commodity_id com_id) {
	return state.world.unit_supply_and_build_commodity_get_base_commodity(com_id);
}



// assume that max speed is measured in ~knots which are roughly 2. of km/h
constexpr float vic2_knots_to_km_per_day = 24.f * 2.f;
constexpr float vic2_hull_to_tonn = 20.f;
// measured and provided via port capacity
constexpr float vic2_ship_crew_size = 150.f;
constexpr float cargo_ship_maintenance_reduction = 0.01f;

constexpr float base_gold_rgo_size = 2500.0f;
constexpr float base_gold_rgo_potential = 5000.0f;

float pop_min_wage_factor(sys::state& state, dcon::nation_id n) {
	return state.world.nation_get_modifier_values(n, sys::national_mod_offsets::minimum_wage);
}
template<typename T>
ve::fp_vector ve_pop_min_wage_factor(sys::state& state, T n) {
	return state.world.nation_get_modifier_values(n, sys::national_mod_offsets::minimum_wage);
}
template<typename T>
ve::fp_vector ve_farmer_min_wage(sys::state& state, T markets, ve::fp_vector min_wage_factor) {
	auto life = state.world.market_get_life_needs_costs(markets, state.culture_definitions.farmers);
	auto everyday = state.world.market_get_everyday_needs_costs(markets, state.culture_definitions.farmers);
	return min_wage_factor * (life + everyday) * 1.1f;
}

template<typename T>
ve::fp_vector ve_laborer_min_wage(sys::state& state, T markets, ve::fp_vector min_wage_factor) {
	auto life = state.world.market_get_life_needs_costs(markets, state.culture_definitions.laborers);
	auto everyday = state.world.market_get_everyday_needs_costs(markets, state.culture_definitions.laborers);
	return min_wage_factor * (life + everyday) * 1.1f;
}
float farmer_min_wage(sys::state& state, dcon::market_id m, float min_wage_factor) {
	auto life = state.world.market_get_life_needs_costs(m, state.culture_definitions.farmers);
	auto everyday = state.world.market_get_everyday_needs_costs(m, state.culture_definitions.farmers);
	return min_wage_factor * (life + everyday) * 1.1f;
}
float laborer_min_wage(sys::state& state, dcon::market_id m, float min_wage_factor) {
	auto life = state.world.market_get_life_needs_costs(m, state.culture_definitions.laborers);
	auto everyday = state.world.market_get_everyday_needs_costs(m, state.culture_definitions.laborers);
	return min_wage_factor * (life + everyday) * 1.1f;
}

constexpr inline float expected_savings_per_capita = 0.0001f;

void sanity_check([[maybe_unused]] sys::state& state) {
/*
	state.world.for_each_nation([&](auto nid) {
		assert(std::isfinite(state.world.nation_get_stockpiles(nid, money)));
	});
	state.world.for_each_commodity([&](auto cid) {
		state.world.for_each_market([&](auto mid) {
			assert(state.world.market_get_price(mid, cid) > 0.f);
		});
	});
*/
#ifdef NDEBUG
#else
	/*
	ve::fp_vector total{};
	state.world.execute_serial_over_pop([&](auto ids) {
		total = total + state.world.pop_get_savings(ids);
	});
	assert(total.reduce() > 0.f);
	*/
	//assert(state.inflation > 0.1f && state.inflation < 10.f);
#endif
}

bool can_take_loans(sys::state& state, dcon::nation_id n) {
	if(!state.world.nation_get_is_player_controlled(n) || !state.world.nation_get_is_debt_spending(n))
		return false;

	/*
	A country cannot borrow if it is less than define:BANKRUPTCY_EXTERNAL_LOAN_YEARS since their last bankruptcy.
	*/
	auto last_br = state.world.nation_get_bankrupt_until(n);
	if(last_br && state.current_date < last_br)
		return false;

	return true;
}

float interest_payment(sys::state& state, dcon::nation_id n) {
	/*
	Every day, a nation must pay its creditors. It must pay national-modifier-to-loan-interest x debt-amount x interest-to-debt-holder-rate / 30
	When a nation takes a loan, the interest-to-debt-holder-rate is set at nation-taking-the-loan-technology-loan-interest-modifier + define:LOAN_BASE_INTEREST, with a minimum of 0.01.
	*/
	auto debt = state.world.nation_get_local_loan(n);
	return debt * std::max(0.01f, (state.world.nation_get_modifier_values(n, sys::national_mod_offsets::loan_interest) + 1.0f) * state.defines.loan_base_interest) / 30.0f;
}
float max_loan(sys::state& state, dcon::nation_id n) {
	/*
	There is an income cap to how much may be borrowed, namely: define:MAX_LOAN_CAP_FROM_BANKS x (national-modifier-to-max-loan-amount + 1) x national-tax-base.
	*/
	auto mod = (state.world.nation_get_modifier_values(n, sys::national_mod_offsets::max_loan_modifier) + 1.0f);
	auto total_tax_base = state.world.nation_get_total_rich_income(n) + state.world.nation_get_total_middle_income(n) + state.world.nation_get_total_poor_income(n);
	return std::max(0.0f, (total_tax_base + state.world.nation_get_national_bank(n)) * mod);
}

int32_t most_recent_price_record_index(sys::state& state, int offset_days) {
	auto offset_positive = (offset_days % (price_history_length << 4) + (price_history_length << 4));
	return ((state.current_date.value + offset_positive) >> 4) % price_history_length;
}
int32_t previous_price_record_index(sys::state& state) {
	return ((state.current_date.value >> 4) + price_history_length - 1) % price_history_length;
}

int32_t most_recent_gdp_record_index(sys::state& state, int offset_days) {
	auto date = state.current_date.to_ymd(state.start_date);
	auto quarter_offset = (offset_days / 90);
	quarter_offset = (quarter_offset % gdp_history_length + gdp_history_length);
	return (date.year * 4 + date.month / 3 + quarter_offset) % gdp_history_length;
}
int32_t previous_gdp_record_index(sys::state& state) {
	auto date = state.current_date.to_ymd(state.start_date);
	return ((date.year * 4 + date.month / 3) + gdp_history_length - 1) % gdp_history_length;
}


struct spending_cost {
	float administration;
	float construction;
	float other;
	float total;
	float army;
	float navy;
	float stockpile;
};

// ===== LOCAL FORK (not upstream) =====
// Read-only S2 government cash trace. The helpers below run only when ALICE_TRACE_GOV_CASH is
// enabled; they never write game state.
static bool gov_cash_trace_active() {
	return trace_gov_cash && !is_presimulation_update();
}

static void ensure_gov_cash_trace_size(sys::state& state) {
	auto const nation_count = size_t(state.world.nation_size());
	auto const market_count = size_t(state.world.market_size());
	auto const commodity_count = size_t(state.world.commodity_size());
	if(gov_budget_day.size() != nation_count) {
		gov_budget_day.assign(nation_count, gov_budget_day_snapshot{});
	}
	if(gov_market_money_before.size() != market_count) {
		gov_market_money_before.assign(market_count, 0.0);
		gov_market_money_after.assign(market_count, 0.0);
	}
	if(gov_market_good_day.size() != market_count * commodity_count) {
		gov_market_good_day.assign(market_count * commodity_count, gov_market_good_day_snapshot{});
	}
}

static void trace_gov_cash_day_start(sys::state& state) {
	if(!gov_cash_trace_active())
		return;
	ensure_gov_cash_trace_size(state);
	std::fill(gov_budget_day.begin(), gov_budget_day.end(), gov_budget_day_snapshot{});
	std::fill(gov_market_good_day.begin(), gov_market_good_day.end(), gov_market_good_day_snapshot{});
	std::fill(gov_market_money_before.begin(), gov_market_money_before.end(), 0.0);
	std::fill(gov_market_money_after.begin(), gov_market_money_after.end(), 0.0);
}

static void trace_gov_cash_money_before(sys::state& state) {
	if(!gov_cash_trace_active())
		return;
	ensure_gov_cash_trace_size(state);
	state.world.for_each_market([&](dcon::market_id m) {
		if(size_t(m.index()) < gov_market_money_before.size()) {
			gov_market_money_before[size_t(m.index())] = double(state.world.market_get_stockpile(m, economy::money));
		}
	});
}

static void trace_gov_cash_money_after(sys::state& state) {
	if(!gov_cash_trace_active())
		return;
	ensure_gov_cash_trace_size(state);
	state.world.for_each_market([&](dcon::market_id m) {
		if(size_t(m.index()) < gov_market_money_after.size()) {
			gov_market_money_after[size_t(m.index())] = double(state.world.market_get_stockpile(m, economy::money));
		}
	});
}

static void trace_gov_budget_snapshot(
	sys::state& state,
	dcon::nation_id n,
	float base_budget,
	spending_cost const& costs,
	float spending_scale,
	float required_funding,
	float additional_funding,
	float treasury_before_budget,
	float treasury_after_budget_debit,
	float treasury_after_financing
) {
	if(!gov_cash_trace_active() || size_t(n.index()) >= gov_budget_day.size())
		return;
	auto& out = gov_budget_day[size_t(n.index())];
	out.base_budget = double(base_budget);
	out.admin_est = double(costs.administration);
	out.army_est = double(costs.army);
	out.navy_est = double(costs.navy);
	out.construction_est = double(costs.construction);
	out.stockpile_est = double(costs.stockpile);
	out.other_est = double(costs.other);
	out.total_est = double(costs.total);
	out.required_funding = double(required_funding);
	out.additional_funding = double(additional_funding);
	out.spending_scale = double(spending_scale);
	out.budget_debit = double(std::max(0.f, treasury_before_budget - treasury_after_budget_debit));
	out.treasury_after_interest = double(treasury_before_budget);
	out.treasury_after_budget_debit = double(treasury_after_budget_debit);
	out.treasury_after_financing = double(treasury_after_financing);
	out.valid = true;
}

static void trace_gov_register_demand(
	sys::state& state,
	dcon::nation_id n,
	dcon::market_id m,
	dcon::commodity_id c,
	float army_qty,
	float navy_qty,
	float construction_qty,
	float stockpile_qty,
	float total_scaled_qty,
	float price,
	float spending_scale
) {
	if(!gov_cash_trace_active())
		return;
	if(!(army_qty > 0.f || navy_qty > 0.f || construction_qty > 0.f
		|| stockpile_qty > 0.f || total_scaled_qty > 0.f))
		return;
	ensure_gov_cash_trace_size(state);
	auto const commodity_count = size_t(state.world.commodity_size());
	auto const index = size_t(m.index()) * commodity_count + size_t(c.index());
	if(index >= gov_market_good_day.size() || size_t(n.index()) >= gov_budget_day.size())
		return;
	auto& good = gov_market_good_day[index];
	if(!good.valid) {
		good.valid = true;
		good.nation_index = uint32_t(n.index());
	}
	good.army_demand_qty = double(army_qty) * double(spending_scale);
	good.navy_demand_qty = double(navy_qty) * double(spending_scale);
	good.construction_demand_qty = double(construction_qty) * double(spending_scale);
	good.stockpile_demand_qty = double(stockpile_qty) * double(spending_scale);
	good.total_demand_qty = double(total_scaled_qty);
	good.price = double(price);
	good.spending_scale = double(spending_scale);
	good.registered_value = double(total_scaled_qty) * double(price);
	auto& nation = gov_budget_day[size_t(n.index())];
	nation.demand_qty += double(total_scaled_qty);
	nation.registered_value += double(total_scaled_qty) * double(price);
	nation.valid = true;
}

static void trace_gov_refund_good(
	sys::state& state,
	dcon::nation_id n,
	dcon::market_id m,
	dcon::commodity_id c,
	float combined_demand,
	float price,
	float spending_scale,
	float sat,
	float refund_nominal,
	float delivered_qty
) {
	if(!gov_cash_trace_active())
		return;
	ensure_gov_cash_trace_size(state);
	auto const commodity_count = size_t(state.world.commodity_size());
	auto const index = size_t(m.index()) * commodity_count + size_t(c.index());
	if(index >= gov_market_good_day.size() || size_t(n.index()) >= gov_budget_day.size())
		return;
	auto& good = gov_market_good_day[index];
	if(!good.valid) {
		good.valid = true;
		good.nation_index = uint32_t(n.index());
	}
	good.price = double(price);
	good.spending_scale = double(spending_scale);
	good.sat = double(sat);
	auto const requested_qty = double(combined_demand) * double(spending_scale) * double(sat);
	auto const delivered_scale = requested_qty > 0.0
		? std::clamp(double(delivered_qty) / requested_qty, 0.0, 1.0)
		: 0.0;
	good.total_bought_qty = double(delivered_qty);
	good.army_bought_qty = good.army_demand_qty * double(sat) * delivered_scale;
	good.navy_bought_qty = good.navy_demand_qty * double(sat) * delivered_scale;
	good.construction_bought_qty = good.construction_demand_qty * double(sat) * delivered_scale;
	good.stockpile_bought_qty = good.stockpile_demand_qty * double(sat) * delivered_scale;
	good.stockpile_added_qty = good.total_bought_qty;
	good.stockpile_added_value = good.total_bought_qty * double(price);
	good.refund_nominal = double(refund_nominal);
	auto& nation = gov_budget_day[size_t(n.index())];
	nation.bought_qty += good.total_bought_qty;
	nation.bought_value += good.stockpile_added_value;
	nation.stockpile_added_qty += good.stockpile_added_qty;
	nation.stockpile_added_value += good.stockpile_added_value;
	nation.refund_goods_nominal += double(refund_nominal);
	nation.valid = true;
}

static void trace_gov_refund_nation(
	sys::state& state,
	dcon::nation_id n,
	float treasury_before_admin_refund,
	float admin_refund,
	float goods_refund_nominal,
	float overseas_refund_nominal,
	float total_refund_nominal,
	float total_refund_paid,
	float treasury_after_refund
) {
	if(!gov_cash_trace_active() || size_t(n.index()) >= gov_budget_day.size())
		return;
	auto& out = gov_budget_day[size_t(n.index())];
	out.treasury_before_admin_refund = double(treasury_before_admin_refund);
	out.admin_refund = double(admin_refund);
	out.refund_goods_nominal = double(goods_refund_nominal);
	out.refund_overseas_nominal = double(overseas_refund_nominal);
	out.refund_total_nominal = double(total_refund_nominal);
	out.refund_total_paid = double(total_refund_paid);
	out.treasury_after_refund = double(treasury_after_refund);
	out.valid = true;
}

spending_cost full_spending_cost(sys::state& state, dcon::nation_id n, float budget);
// Sets army demand to be purchased to govt stockpiles.Will set the demand in states which is deemed the most likely to be able to satisfy the demand locally
void populate_army_consumption(sys::state& state);
// Sets navy demand to be purchased to govt stockpiles.Will set the demand in states which is deemed the most likely to be able to satisfy the demand locally
void populate_navy_consumption(sys::state& state);

// Returns factory types for which commodity is an output good
std::vector<dcon::factory_type_id> commodity_get_factory_types_as_output(sys::state const& state, dcon::commodity_id output_good) {
	std::vector<dcon::factory_type_id> types;
	for(auto t : state.world.in_factory_type) {
		if(t.get_output() == output_good) {
			types.push_back(t);
		}
	}
	return types;
}

void initialize_artisan_distribution(sys::state& state) {
	state.world.province_resize_artisan_score(state.world.commodity_size());
	state.world.province_resize_artisan_actual_production(state.world.commodity_size());

	auto artisans = state.culture_definitions.artisans;
	auto keys = demographics::to_key(state, artisans);

	state.world.for_each_commodity([&](auto cid) {
		province::ve_for_each_land_province(state, [&](auto ids) {
			auto local_artisans = state.world.province_get_demographics(ids, keys);
			state.world.province_set_artisan_score(ids, cid, local_artisans * 0.05f);
		});
	});
}

void initialize_needs_weights(sys::state& state, dcon::market_id n) {
	auto zone = state.world.market_get_zone_from_local_market(n);
	auto nation = state.world.state_instance_get_nation_from_state_ownership(zone);
	{
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			state.world.market_set_life_needs_weights(n, c, 0.001f);
		});
	}
	{
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			state.world.market_set_everyday_needs_weights(n, c, 0.001f);
		});
	}
	{
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			state.world.market_set_luxury_needs_weights(n, c, 0.001f);
		});
	}
	state.world.for_each_consumption_category([&](auto weights_id) {
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			auto index = c.index() + weights_id.index() * state.world.commodity_size();
			state.world.market_set_local_consumption_weights(n, index, 0.01f);
		});
	});
}

/*
Need weight allows pops to not promise buying "hopeless" items and avoid generating demand on them
There is base growth to avoid being stuck at 0
It's modified by local availability and price
*/

// LOCAL TRACE (ALICE_TRACE_WEIGHT_DECOMP): read-only grain need-weight decomposition per market.
static bool const trace_weight_decomp = []() {
	auto s = std::getenv("ALICE_TRACE_WEIGHT_DECOMP");
	return s && std::atoi(s) != 0;
}();
static bool const weight_fix = []() {
	auto s = std::getenv("ALICE_EXP_WEIGHT_FIX");
	return s && std::atoi(s) != 0;
}();
static bool const weight_normalize = []() {
	auto s = std::getenv("ALICE_EXP_WEIGHT_NORMALIZE");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_FIXED_NEED_WEIGHTS=1): keep the base need quantities as the
// demand weights instead of drifting them with local price and availability. Budgets and
// prices still decide how much is bought; this only removes the unstable weight feedback.
// Default 0 keeps upstream behaviour.
static bool const fixed_need_weights = []() {
	auto s = std::getenv("ALICE_EXP_FIXED_NEED_WEIGHTS");
	// LOCAL DEFAULT (landing branch): ON. The drifting weights use a penalty of
	// 1.5 * life_count (about 1364 for this mod's twelve poptypes) against a reward of 10, a
	// ratio of roughly 136 to 1, so every weight walks down to the floor once a good is even
	// briefly scarce. A pop then "wants" less of a good precisely because that good is hard to
	// get, which inverts the intended direction, and it also makes the satisfaction ratio
	// meaningless because the denominator shrinks with it. Measured on seed 1234, grain's
	// effective weight fell from 0.144 to 0.0021 and registered grain demand from 59,662 to
	// 1,417 while 72M units sat in warehouses.
	//
	// With the weights held at their base values (three seeds, 20 years):
	//   satisfaction 0.187 -> 0.291..0.299 (spread 2.6% across seeds)
	//   gdp_real     3.67e5 -> 4.02..4.35e5
	//   paasche      0.995 -> 0.50..0.60, i.e. goods get cheaper as industry grows
	//   market_money positive at 1856 on all three seeds
	// Forty years on seed 1234 holds satisfaction at 0.286..0.310; market money turns negative
	// from 1864 and bottoms at -8.3e6, two orders of magnitude shallower than the earlier
	// PRICE_BALANCE + FIXED_NEED_WEIGHTS candidate (-1.3e9).
	// ALICE_EXP_FIXED_NEED_WEIGHTS=0 restores drifting weights.
	if(s && std::atoi(s) == 0)
		return false;
	return true;
}();
// LOCAL EXPERIMENT (ALICE_EXP_WEIGHT_SIMPLEX=1): replace the drifting need weights AND the frozen
// default with a multiplicative-weights update on a price-relative share signal. The drifting rule
// (need_weight_change, economy_templates_pure.hpp:96-112) has no interior solution: dw = 0 requires
// a basket share of (10 + cost_life/total_cost) / (1e-4 + 1.5*life_count) ~ 0.8%, while the average
// good holds 2.5% and grain holds 93%, so every weight is driven to the floor and the whole demand
// channel collapses - which is why the frozen default was adopted as a stopgap.
//
// This rule instead derives the weight from a signal that is a RATIO OF SHARES, hence dimensionless
// and scale-free:
//
//   s_c = b_c * price_c   / sum_j b_j * price_j     (current basket share, in [0,1])
//   a_c = b_c * cost_c    / sum_j b_j * cost_j      (same quantities at base cost, in [0,1])
//   g_c = a_c - s_c                                 (in [-1,1], and sum_c g_c = 1 - 1 = 0)
//   x_c = ln(max(w_c, floor))
//   x_c' = x_c + eta * (g_c - x_c)                  (eta = alice_need_simplex_step, 0 < eta <= 1)
//   w_c' = clamp(exp(x_c'), 0, 1)
//
// Fixed point: x* = g, so w* = min(1, exp(g)) in [exp(-1), 1] = [0.368, 1]. Every commodity has a
// unique interior solution and none can reach zero, unlike the drifting rule. The map is a
// contraction with factor (1 - eta) on the invariant box |x| <= 1, so |x'| <= (1-eta)|x| + eta|g| <= 1
// for every 0 < eta <= 1: the iterate stays inside [exp(-1), e] before the clamp and cannot explode.
// eta = 1 is the direct map w = exp(g).
//
// Economic reading: a good that has become relatively expensive has s_c > a_c, so g_c < 0 and its
// weight falls; a relatively cheap good has g_c > 0 and its weight rises, capped at 1. When the
// price vector equals the base cost vector every g_c is zero and every weight returns to 1, i.e.
// the mechanism is inactive exactly where prices are undistorted, and the frozen configuration is
// recovered as a special case. cost_c appears only as the denominator of a share: scaling price and
// cost together leaves s_c and a_c unchanged, and the posted-price rule never reads commodity.cost
// unless the cost-anchored experiments are enabled, so this cannot pull prices.
//
// s_c is per market (price is per market) while a_c is global, so the weights keep their
// cross-market dispersion - the input that feature 9's adjacent-market spread depends on.
// Default 0 keeps the current weights exactly as the switches above leave them.
static bool const weight_simplex = []() {
	auto s = std::getenv("ALICE_EXP_WEIGHT_SIMPLEX");
	// LOCAL DEFAULT (landing branch): ON. This replaces the frozen weights with the multiplicative
	// update described above, so the demand channel stays adaptive instead of being switched off.
	// Measured over 20 years on three seeds, against the same binary with it off:
	//   satisfaction  0.2968..0.3001 (1.1% spread)   vs 0.2909..0.2986 (2.6%) frozen
	//   gdp_real      4.17..4.35e5 (4.2% spread)
	//   paasche       0.53..0.73, bounded
	//   market_money  +1.9e6..+5.8e6, positive on every seed
	// With the step at its default of 0.05 the adaptive response is damped; at 1.0 (a direct jump
	// to the fixed point) prices rise fast enough that the market pool goes negative from 1853 on
	// seed 1234, because the engine has no monetary aggregate to absorb the higher transaction
	// demand. ALICE_EXP_WEIGHT_SIMPLEX=0 restores whatever the switches above produce.
	if(s && std::atoi(s) == 0)
		return false;
	return true;
}();
static bool const demand_share = []() {
	auto s = std::getenv("ALICE_EXP_DEMAND_SHARE");
	return s && std::atoi(s) != 0;
}();
static float const demand_share_elasticity = []() {
	auto s = std::getenv("ALICE_DEMAND_SHARE_ELASTICITY");
	return s ? std::clamp(float(std::atof(s)), 0.f, 5.f) : 1.0f;
}();
static bool const trace_demand_share = []() {
	auto s = std::getenv("ALICE_TRACE_DEMAND_SHARE");
	return s && std::atoi(s) != 0;
}();
static bool const demand_les = []() {
	auto s = std::getenv("ALICE_EXP_DEMAND_LES");
	return s && std::atoi(s) != 0;
}();
// LOCAL EXPERIMENT (ALICE_EXP_DEMAND_LES_ACTUAL=1): allocate life demand from actual
// life-needs spending. Screened 1y seed 1234: GDP 280.8k vs 445.0k, demand 393.7 vs 724.5,
// satisfaction 0.144 vs 0.277. Rejected standalone; income/settlement must be fixed first.
static bool const demand_les_actual = []() {
	auto s = std::getenv("ALICE_EXP_DEMAND_LES_ACTUAL");
	return s && std::atoi(s) != 0;
}();
static bool const demand_les_income = []() {
	auto s = std::getenv("ALICE_EXP_DEMAND_LES_INCOME");
	return s && std::atoi(s) != 0;
}();
static bool const demand_les_flow = []() {
	auto s = std::getenv("ALICE_EXP_DEMAND_LES_FLOW");
	return s && std::atoi(s) != 0;
}();
static bool const demand_les_strata = []() {
	auto s = std::getenv("ALICE_EXP_DEMAND_LES_STRATA");
	return s && std::atoi(s) != 0;
}();
static bool const demand_les_wage = []() {
	auto s = std::getenv("ALICE_EXP_DEMAND_LES_WAGE");
	return s && std::atoi(s) != 0;
}();
static float const life_share_poor = []() {
	auto s = std::getenv("ALICE_LIFE_SHARE_POOR");
	return s ? std::clamp(float(std::atof(s)), 0.01f, 1.f) : 0.70f;
}();
static float const life_share_middle = []() {
	auto s = std::getenv("ALICE_LIFE_SHARE_MIDDLE");
	return s ? std::clamp(float(std::atof(s)), 0.01f, 1.f) : 0.45f;
}();
static float const life_share_rich = []() {
	auto s = std::getenv("ALICE_LIFE_SHARE_RICH");
	return s ? std::clamp(float(std::atof(s)), 0.01f, 1.f) : 0.20f;
}();
static float const demand_life_share = []() {
	auto s = std::getenv("ALICE_DEMAND_LIFE_SHARE");
	return s ? std::clamp(float(std::atof(s)), 0.01f, 1.f) : 0.5f;
}();
static float const demand_les_budget = []() {
	auto s = std::getenv("ALICE_DEMAND_LES_BUDGET");
	return s ? std::clamp(float(std::atof(s)), 0.05f, 5.f) : 0.5f;
}();
static bool const trace_demand_les = []() {
	auto s = std::getenv("ALICE_TRACE_DEMAND_LES");
	return s && std::atoi(s) != 0;
}();
static FILE* demand_les_file = nullptr;
static bool demand_les_file_init = false;
static int last_demand_les_key = -1;
static FILE* demand_share_file = nullptr;
static bool demand_share_file_init = false;
static int last_demand_share_key = -1;
static FILE* weight_decomp_file = nullptr;
static bool weight_decomp_file_init = false;
static int last_weight_decomp_key = -1;
static std::string weight_probe_datebuf;

// LOCAL EXPERIMENT (ALICE_EXP_NEEDS_SHARE=1): allocate each needs category by need share
// (average need of the commodity / total average need) instead of the availability-price drift.
// This keeps base needs registered even when relative prices are distorted. Default 0 = upstream.
static bool const needs_share = []() {
	auto s = std::getenv("ALICE_EXP_NEEDS_SHARE");
	return s && std::atoi(s) != 0;
}();

void rebalance_needs_weights(sys::state& state) {
	bool write_weight_today = false;
	if(trace_weight_decomp) {
		init_grain_commodity(state);
		auto const ymd = state.current_date.to_ymd(state.start_date);
		char datebuf[16];
		std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
		int const key = int(ymd.year) * 10000 + int(ymd.month) * 100 + int(ymd.day);
		if(ymd.day == 1 && key != last_weight_decomp_key) {
			last_weight_decomp_key = key;
			write_weight_today = true;
			weight_probe_datebuf = datebuf;
			if(!weight_decomp_file_init) {
				weight_decomp_file_init = true;
				auto const path = std::getenv("ALICE_WEIGHT_PROBE_FILE");
				if(path) {
					weight_decomp_file = fopen(path, "w");
					if(weight_decomp_file)
						fprintf(weight_decomp_file, "date,market,owner_index,price,availability,weight,base_amount,cost_reasonable,cost_life,life_count,term_avail,term_cost,term_price,term_count,dw,next_weight\n");
				}
			}
		}
	}
	static ve::vectorizable_buffer<float, dcon::commodity_id> average_life_need = ve::vectorizable_buffer<float, dcon::commodity_id>(uint32_t(1));
	static ve::vectorizable_buffer<float, dcon::commodity_id> average_everyday_need = ve::vectorizable_buffer<float, dcon::commodity_id>(uint32_t(1));
	static ve::vectorizable_buffer<float, dcon::commodity_id> average_luxury_need = ve::vectorizable_buffer<float, dcon::commodity_id>(uint32_t(1));
	static bool average_need_bool_buffer_ready = false;

	static float life_count = 1.f;
	static float everyday_count = 1.f;
	static float luxury_count = 1.f;

	if(!average_need_bool_buffer_ready) {
		average_need_bool_buffer_ready = true;
		average_life_need = state.world.commodity_make_vectorizable_float_buffer();
		average_everyday_need = state.world.commodity_make_vectorizable_float_buffer();
		average_luxury_need = state.world.commodity_make_vectorizable_float_buffer();

		state.world.for_each_commodity([&](auto c) {
			auto life_average = 0.f;
			auto everyday_average = 0.f;
			auto luxury_average = 0.f;

			state.world.for_each_pop_type([&](auto t) {
				life_average += state.world.pop_type_get_life_needs(t, c);
				everyday_average += state.world.pop_type_get_everyday_needs(t, c);
				luxury_average += state.world.pop_type_get_luxury_needs(t, c);
			});

			life_average /= float(state.world.pop_type_size());
			everyday_average /= float(state.world.pop_type_size());
			luxury_average /= float(state.world.pop_type_size());

			average_life_need.set(c, life_average);
			average_everyday_need.set(c, everyday_average);
			average_luxury_need.set(c, luxury_average);

			life_count += life_average;
			everyday_count += everyday_average;
			luxury_count += luxury_average;
		});
	}

	state.world.execute_parallel_over_market([&](auto market){
		ve::fp_vector local_cost_life { economy::price_properties::commodity::min };
		ve::fp_vector local_cost_everyday{ economy::price_properties::commodity::min };
		ve::fp_vector local_cost_luxury{ economy::price_properties::commodity::min };

		ve::fp_vector local_cost_reasonable { economy::price_properties::commodity::min };

		auto local_zone = state.world.market_get_zone_from_local_market(market);
		auto local_capital = state.world.state_instance_get_capital(local_zone);
		auto local_base_wage = economy::price_properties::commodity::min + state.world.province_get_labor_price(local_capital, labor::basic_education) * state.defines.alice_needs_scaling_factor;

		// LOCAL EXPERIMENT (ALICE_EXP_WEIGHT_SIMPLEX=1): the same need basket valued at the STATIC
		// base cost (commodity.cost) instead of the posted price. Read only by the weight_simplex
		// block below; computed unconditionally so the disabled build is unchanged in behaviour.
		ve::fp_vector local_cost_life_base{ economy::price_properties::commodity::min };
		ve::fp_vector local_cost_everyday_base{ economy::price_properties::commodity::min };
		ve::fp_vector local_cost_luxury_base{ economy::price_properties::commodity::min };

		state.world.for_each_commodity([&](auto cid) {
			auto base_life = average_life_need.get(cid);
			auto base_everyday = average_everyday_need.get(cid);
			auto base_luxury = average_luxury_need.get(cid);

			auto price = state.world.market_get_price(market, cid);
			auto base_cost = ve::fp_vector{ state.world.commodity_get_cost(cid) };

			auto w_life = state.world.market_get_life_needs_weights(market, cid);
			auto w_everyday = state.world.market_get_everyday_needs_weights(market, cid);
			auto w_luxury = state.world.market_get_luxury_needs_weights(market, cid);

			local_cost_reasonable = local_cost_reasonable + w_life * base_life * price + w_everyday * base_everyday * price * 0.000'000'1f;

			local_cost_life = local_cost_life + base_life * price;
			local_cost_everyday = local_cost_everyday + base_everyday * price;
			local_cost_luxury = local_cost_luxury + base_luxury * price;

			local_cost_life_base = local_cost_life_base + base_life * base_cost;
			local_cost_everyday_base = local_cost_everyday_base + base_everyday * base_cost;
			local_cost_luxury_base = local_cost_luxury_base + base_luxury * base_cost;
		});

		local_cost_reasonable = ve::min(local_base_wage * 20.f, local_cost_reasonable);

		auto old_total_life = ve::fp_vector{ 0.f };
		auto old_total_everyday = ve::fp_vector{ 0.f };
		auto old_total_luxury = ve::fp_vector{ 0.f };
		if(weight_normalize) {
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				old_total_life = old_total_life + state.world.market_get_life_needs_weights(market, c) * average_life_need.get(c);
				old_total_everyday = old_total_everyday + state.world.market_get_everyday_needs_weights(market, c) * average_everyday_need.get(c);
				old_total_luxury = old_total_luxury + state.world.market_get_luxury_needs_weights(market, c) * average_luxury_need.get(c);
			});
		}

		state.world.for_each_commodity([&](dcon::commodity_id c) {
			auto price = state.world.market_get_price(market, c);
			auto available = state.world.market_get_expected_probability_to_buy(market, c);

			auto w_life = state.world.market_get_life_needs_weights(market, c);
			auto w_everyday = state.world.market_get_everyday_needs_weights(market, c);
			auto w_luxury = state.world.market_get_luxury_needs_weights(market, c);

			auto needed_life = average_life_need.get(c);
			auto needed_everyday = average_everyday_need.get(c);
			auto needed_luxury = average_luxury_need.get(c);

			ve::fp_vector dw_life = need_weight_change<ve::fp_vector, ve::fp_vector>(local_cost_reasonable, price, available, w_life, needed_life, local_cost_life, life_count);
			ve::fp_vector dw_everyday = need_weight_change<ve::fp_vector, ve::fp_vector>(local_cost_reasonable, price, available, w_everyday, needed_everyday, local_cost_everyday, everyday_count);
			ve::fp_vector dw_luxury = need_weight_change<ve::fp_vector, ve::fp_vector>(local_cost_reasonable, price, available, w_luxury, needed_luxury, local_cost_luxury, luxury_count);

			if(weight_fix) {
				auto const denom_life = local_cost_life + 0.000001f;
				auto const denom_everyday = local_cost_everyday + 0.000001f;
				auto const denom_luxury = local_cost_luxury + 0.000001f;
				auto const cost_reasonable_safe = local_cost_reasonable + 0.000001f;
				dw_life = dw_life
					- (-1.5f * life_count * needed_life * price / denom_life)
					+ (-1.5f * needed_life * price / denom_life)
					- (-price * needed_life / (cost_reasonable_safe * 10'000.f))
					+ (-price * needed_life / (denom_life * 10'000.f));
				dw_everyday = dw_everyday
					- (-1.5f * everyday_count * needed_everyday * price / denom_everyday)
					+ (-1.5f * needed_everyday * price / denom_everyday)
					- (-price * needed_everyday / (cost_reasonable_safe * 10'000.f))
					+ (-price * needed_everyday / (denom_everyday * 10'000.f));
				dw_luxury = dw_luxury
					- (-1.5f * luxury_count * needed_luxury * price / denom_luxury)
					+ (-1.5f * needed_luxury * price / denom_luxury)
					- (-price * needed_luxury / (cost_reasonable_safe * 10'000.f))
					+ (-price * needed_luxury / (denom_luxury * 10'000.f));
			}

			if(write_weight_today && c == grain_commodity && weight_decomp_file) {
				auto const owners = state.world.state_instance_get_nation_from_state_ownership(local_zone);
				ve::apply([&](dcon::market_id m, dcon::nation_id n, float pr, float av, float w, float base, float cr, float cl, float lc, float t1, float t2, float t3, float t4, float dwv, float nw) {
					fprintf(weight_decomp_file, "%s,%d,%d,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g,%.6g\n",
						weight_probe_datebuf.c_str(), int(m.index()), int(n.index()), double(pr), double(av), double(w), double(base), double(cr), double(cl), double(lc),
						double(t1), double(t2), double(t3), double(t4), double(dwv), double(nw));
				}, market, owners, price, available, w_life, needed_life,
					local_cost_reasonable, local_cost_life, life_count,
					10.f * ve::max(ve::fp_vector{0.f}, 2.f * available * available - 1.f),
					local_cost_reasonable / local_cost_life,
					-(price * needed_life) / (local_cost_life * 10'000.f),
					-(1.5f * life_count * needed_life * price) / local_cost_life,
					dw_life,
					ve::max(ve::fp_vector{0.f}, ve::min(ve::fp_vector{1.f}, w_life + dw_life * 10.f * state.defines.alice_need_drift_speed)));
			}

			if(needs_share) {
				w_life = ve::min(ve::fp_vector{ 1.f }, needed_life / life_count);
			} else {
				w_life = ve::max(ve::fp_vector{0.f}, ve::min(ve::fp_vector{1.f}, w_life + dw_life * 10.f * state.defines.alice_need_drift_speed));
			}
			w_everyday = ve::max(ve::fp_vector{ 0.f }, ve::min(ve::fp_vector{ 1.f }, w_everyday + dw_everyday * 10.f * state.defines.alice_need_drift_speed));
			w_luxury = ve::max(ve::fp_vector{ 0.f }, ve::min(ve::fp_vector{ 1.f }, w_luxury + dw_luxury * 10.f * state.defines.alice_need_drift_speed));
			if(fixed_need_weights) {
				w_life = ve::fp_vector{ 1.f };
				w_everyday = ve::fp_vector{ 1.f };
				w_luxury = ve::fp_vector{ 1.f };
			}

			// LOCAL EXPERIMENT (ALICE_EXP_WEIGHT_SIMPLEX=1): multiplicative weights on the price-relative
			// share gap. Placed after the frozen default so that, with the switch off, every weight is
			// exactly what the switches above produced. See the flag comment for the fixed point
			// w* = min(1, exp(g)) and the contraction argument.
			if(weight_simplex) {
				auto const simplex_step = ve::fp_vector{ std::clamp(state.defines.alice_need_simplex_step, 0.0001f, 1.f) };
				auto const weight_floor = ve::fp_vector{ 0.05f };
				auto const base_life_cost = ve::fp_vector{ state.world.commodity_get_cost(c) };
				auto const safe_price = ve::max(ve::fp_vector{ economy::price_properties::commodity::min }, price);
				auto const safe_cur_life = ve::max(ve::fp_vector{ economy::price_properties::commodity::min }, local_cost_life);
				auto const safe_base_life = ve::max(ve::fp_vector{ economy::price_properties::commodity::min }, local_cost_life_base);
				auto const safe_cur_everyday = ve::max(ve::fp_vector{ economy::price_properties::commodity::min }, local_cost_everyday);
				auto const safe_base_everyday = ve::max(ve::fp_vector{ economy::price_properties::commodity::min }, local_cost_everyday_base);
				auto const safe_cur_luxury = ve::max(ve::fp_vector{ economy::price_properties::commodity::min }, local_cost_luxury);
				auto const safe_base_luxury = ve::max(ve::fp_vector{ economy::price_properties::commodity::min }, local_cost_luxury_base);
				auto const g_life = (needed_life * base_life_cost) / safe_base_life - (needed_life * safe_price) / safe_cur_life;
				auto const g_everyday = (needed_everyday * base_life_cost) / safe_base_everyday - (needed_everyday * safe_price) / safe_cur_everyday;
				auto const g_luxury = (needed_luxury * base_life_cost) / safe_base_luxury - (needed_luxury * safe_price) / safe_cur_luxury;
				auto const x_life = ve::apply([](float v) { return std::log(v); }, ve::max(weight_floor, w_life));
				auto const x_everyday = ve::apply([](float v) { return std::log(v); }, ve::max(weight_floor, w_everyday));
				auto const x_luxury = ve::apply([](float v) { return std::log(v); }, ve::max(weight_floor, w_luxury));
				auto const x_life_next = x_life + simplex_step * (g_life - x_life);
				auto const x_everyday_next = x_everyday + simplex_step * (g_everyday - x_everyday);
				auto const x_luxury_next = x_luxury + simplex_step * (g_luxury - x_luxury);
				auto const life_weight_simplex = ve::apply([](float v) { return std::exp(v); }, x_life_next);
				auto const everyday_weight_simplex = ve::apply([](float v) { return std::exp(v); }, x_everyday_next);
				auto const luxury_weight_simplex = ve::apply([](float v) { return std::exp(v); }, x_luxury_next);
				w_life = ve::min(ve::fp_vector{ 1.f }, ve::max(ve::fp_vector{ 0.f }, life_weight_simplex));
				w_everyday = ve::min(ve::fp_vector{ 1.f }, ve::max(ve::fp_vector{ 0.f }, everyday_weight_simplex));
				w_luxury = ve::min(ve::fp_vector{ 1.f }, ve::max(ve::fp_vector{ 0.f }, luxury_weight_simplex));
			}

			state.world.market_set_life_needs_weights(market, c, w_life);
			state.world.market_set_everyday_needs_weights(market, c, w_everyday);
			state.world.market_set_luxury_needs_weights(market, c, w_luxury);
		});

		if(weight_normalize) {
			auto new_total_life = ve::fp_vector{ 0.f };
			auto new_total_everyday = ve::fp_vector{ 0.f };
			auto new_total_luxury = ve::fp_vector{ 0.f };
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				new_total_life = new_total_life + state.world.market_get_life_needs_weights(market, c) * average_life_need.get(c);
				new_total_everyday = new_total_everyday + state.world.market_get_everyday_needs_weights(market, c) * average_everyday_need.get(c);
				new_total_luxury = new_total_luxury + state.world.market_get_luxury_needs_weights(market, c) * average_luxury_need.get(c);
			});
			ve::fp_vector life_scale = ve::select(new_total_life > old_total_life && new_total_life > 0.f, old_total_life / new_total_life, ve::fp_vector{ 1.f });
			ve::fp_vector everyday_scale = ve::select(new_total_everyday > old_total_everyday && new_total_everyday > 0.f, old_total_everyday / new_total_everyday, ve::fp_vector{ 1.f });
			ve::fp_vector luxury_scale = ve::select(new_total_luxury > old_total_luxury && new_total_luxury > 0.f, old_total_luxury / new_total_luxury, ve::fp_vector{ 1.f });
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				state.world.market_set_life_needs_weights(market, c, ve::min(ve::fp_vector{ 1.f }, state.world.market_get_life_needs_weights(market, c) * life_scale));
				state.world.market_set_everyday_needs_weights(market, c, ve::min(ve::fp_vector{ 1.f }, state.world.market_get_everyday_needs_weights(market, c) * everyday_scale));
				state.world.market_set_luxury_needs_weights(market, c, ve::min(ve::fp_vector{ 1.f }, state.world.market_get_luxury_needs_weights(market, c) * luxury_scale));
			});
		}
	});

	if(demand_share) {
		bool write_share_today = false;
		if(trace_demand_share) {
			auto const ymd = state.current_date.to_ymd(state.start_date);
			int const key = int(ymd.year) * 10000 + int(ymd.month) * 100 + int(ymd.day);
			if(ymd.day == 1 && key != last_demand_share_key) {
				last_demand_share_key = key;
				write_share_today = true;
				if(!demand_share_file_init) {
					demand_share_file_init = true;
					auto const path = std::getenv("ALICE_DEMAND_SHARE_FILE");
					if(path) {
						demand_share_file = fopen(path, "w");
						if(demand_share_file)
							fprintf(demand_share_file, "date,market,owner_index,sum_share,sum_base_weight,life_count,grain_weight,grain_share,grain_alpha,grain_price\n");
					}
				}
			}
		}
		state.world.for_each_market([&](dcon::market_id m) {
			double sum = 0.0;
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const alpha = double(average_life_need.get(c));
				if(alpha <= 0.0)
					return;
				auto const p = double(state.world.market_get_price(m, c)) + 0.000000001;
				sum += alpha * std::pow(p, -double(demand_share_elasticity));
			});
			if(!(sum > 0.0) || !std::isfinite(sum))
				return;
			double sum_share = 0.0;
			double sum_base_weight = 0.0;
			double grain_weight = 0.0;
			double grain_share = 0.0;
			double grain_alpha = 0.0;
			double grain_price = 0.0;
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const alpha = double(average_life_need.get(c));
				if(alpha <= 0.0)
					return;
				auto const p = double(state.world.market_get_price(m, c)) + 0.000000001;
				auto const share = alpha * std::pow(p, -double(demand_share_elasticity)) / sum;
				auto weight = float(double(life_count) * share / alpha);
				weight = std::clamp(weight, 0.f, 1.f);
				state.world.market_set_life_needs_weights(m, c, weight);
				sum_share += share;
				sum_base_weight += alpha * double(weight);
				if(c == grain_commodity) {
					grain_weight = double(weight);
					grain_share = share;
					grain_alpha = alpha;
					grain_price = p;
				}
			});
			if(write_share_today && demand_share_file) {
				auto const zone = state.world.market_get_zone_from_local_market(m);
				auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
				char datebuf[16];
				auto const ymd = state.current_date.to_ymd(state.start_date);
				std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
				fprintf(demand_share_file, "%s,%d,%d,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g\n",
					datebuf, int(m.index()), int(owner.index()), sum_share, sum_base_weight, double(life_count),
					grain_weight, grain_share, grain_alpha, grain_price);
			}
		});
		if(write_share_today && demand_share_file)
			fflush(demand_share_file);
	}

	if(demand_les) {
		bool write_les_today = false;
		if(trace_demand_les) {
			auto const ymd = state.current_date.to_ymd(state.start_date);
			int const key = int(ymd.year) * 10000 + int(ymd.month) * 100 + int(ymd.day);
			if(ymd.day == 1 && key != last_demand_les_key) {
				last_demand_les_key = key;
				write_les_today = true;
				if(!demand_les_file_init) {
					demand_les_file_init = true;
					auto const path = std::getenv("ALICE_DEMAND_LES_FILE");
					if(path) {
						demand_les_file = fopen(path, "w");
						if(demand_les_file)
							fprintf(demand_les_file, "date,market,owner_index,budget,subsistence,sum_pq,grain_weight,grain_q,min_q\n");
					}
				}
			}
		}
		state.world.for_each_market([&](dcon::market_id m) {
			auto const zone = state.world.market_get_zone_from_local_market(m);
			auto const nation = state.world.state_instance_get_nation_from_state_ownership(zone);
			auto const poor_mul = state.world.nation_get_modifier_values(nation, sys::national_mod_offsets::poor_life_needs) + 1.f;
			auto const mid_mul = state.world.nation_get_modifier_values(nation, sys::national_mod_offsets::middle_life_needs) + 1.f;
			auto const rich_mul = state.world.nation_get_modifier_values(nation, sys::national_mod_offsets::rich_life_needs) + 1.f;
			double K = 0.0;
			state.world.for_each_pop_type([&](dcon::pop_type_id pt) {
				auto const scale = double(state.world.market_get_life_needs_scale(m, pt));
				auto const strata = state.world.pop_type_get_strata(pt);
				auto const mul = strata == 0 ? double(poor_mul) : (strata == 1 ? double(mid_mul) : double(rich_mul));
				K += scale * mul * double(state.defines.alice_lf_needs_scale);
			});
			if(!(K > 0.0) || !std::isfinite(K))
				return;
			double sum_gamma = 0.0;
			double subs = 0.0;
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const gamma = double(average_life_need.get(c));
				if(gamma <= 0.0)
					return;
				auto const p = double(state.world.market_get_price(m, c)) + 0.000000001;
				sum_gamma += gamma;
				subs += K * p * gamma;
			});
			if(!(sum_gamma > 0.0) || !(subs > 0.0) || !std::isfinite(subs))
				return;
			double budget = 0.0;
			if(demand_les_strata) {
				state.world.for_each_pop_type([&](dcon::pop_type_id pt) {
					auto const strata = state.world.pop_type_get_strata(pt);
					auto const share = strata == 0 ? double(life_share_poor) : (strata == 1 ? double(life_share_middle) : double(life_share_rich));
					budget += share * double(demand_les_wage
						? economy::pops::market_poptype_wage_income(m, pt)
						: economy::pops::market_poptype_income(m, pt));
				});
			} else if(demand_les_flow) {
				budget = double(demand_life_share) * double(economy::pops::market_daily_income(m));
			} else if(demand_les_income) {
				budget = double(demand_life_share) * double(economy::pops::market_disposable_income(m));
			} else if(demand_les_actual) {
				budget = double(economy::pops::market_life_needs_spending(m));
			} else {
				budget = double(demand_les_budget) * subs;
			}
			double sum_pq = 0.0;
			double grain_weight = 0.0;
			double grain_q = 0.0;
			double min_q = 1e30;
			double const prior = 1.0 / sum_gamma;
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const gamma = double(average_life_need.get(c));
				if(gamma <= 0.0)
					return;
				auto const p = double(state.world.market_get_price(m, c)) + 0.000000001;
				double q = 0.0;
				double weight = 0.0;
				if(!(budget > 0.0)) {
					weight = prior;
					q = gamma * K * weight;
				} else if(budget <= subs) {
					q = gamma * K * (budget / subs);
					weight = q / (gamma * K);
				} else {
					auto const beta = gamma / sum_gamma;
					q = gamma * K + (beta / p) * (budget - subs);
					weight = q / (gamma * K);
				}
				state.world.market_set_life_needs_weights(m, c, weight);
				sum_pq += p * q;
				min_q = std::min(min_q, q);
				if(c == grain_commodity) {
					grain_weight = double(weight);
					grain_q = q;
				}
			});
			if(write_les_today && demand_les_file) {
				char datebuf[16];
				auto const ymd = state.current_date.to_ymd(state.start_date);
				std::snprintf(datebuf, sizeof(datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
				fprintf(demand_les_file, "%s,%d,%d,%.8g,%.8g,%.8g,%.8g,%.8g,%.8g\n",
					datebuf, int(m.index()), int(nation.index()), budget, subs, sum_pq, grain_weight, grain_q, min_q);
			}
		});
		if(write_les_today && demand_les_file)
			fflush(demand_les_file);
	}
}


void convert_commodities_into_ingredients(
	sys::state& state,
	std::vector<float>& buffer_commodities,
	std::vector<float>& buffer_ingredients,
	std::vector<float>& buffer_weights
) {
	state.world.for_each_commodity([&](dcon::commodity_id c) {
		float amount = buffer_commodities[c.index()];

		if(state.world.commodity_get_rgo_amount(c) > 0.f) {
			buffer_ingredients[c.index()] += amount;
		} else {
			//calculate input vectors weights:
			std::vector<float> weights;
			float total_weight = 0.f;
			float non_zero_count = 0.f;

			state.world.for_each_factory_type([&](dcon::factory_type_id t) {
				auto o = state.world.factory_type_get_output(t);
				if(o == c) {
					auto& inputs = state.world.factory_type_get_inputs(t);

					float weight_current = 0;

					for(uint32_t i = 0; i < economy::commodity_set::set_size; ++i) {
						if(inputs.commodity_type[i]) {
							float weight_input = buffer_weights[inputs.commodity_type[i].index()];
							total_weight += weight_input;
							weight_current += weight_input;
						} else {
							break;
						}
					}

					if(weight_current > 0.f)
						non_zero_count++;

					weights.push_back(weight_current);
				}
			});

			if(total_weight == 0) {
				for(size_t i = 0; i < weights.size(); i++) {
					weights[i] = 1.f;
					total_weight++;
				}
			} else {
				float average_weight = total_weight / non_zero_count;
				for(size_t i = 0; i < weights.size(); i++) {
					if(weights[i] == 0.f) {
						weights[i] = average_weight;
						total_weight += average_weight;
					}
				}
			}

			//now we have weights and can use them for transformation of output into ingredients:
			size_t index = 0;

			state.world.for_each_factory_type([&](dcon::factory_type_id t) {
				auto o = state.world.factory_type_get_output(t);
				if(o == c) {
					auto& inputs = state.world.factory_type_get_inputs(t);
					float output_power = state.world.factory_type_get_output_amount(t);

					float weight_current = weights[index] / total_weight;
					index++;

					for(uint32_t i = 0; i < economy::commodity_set::set_size; ++i) {
						if(inputs.commodity_type[i]) {

							buffer_ingredients[inputs.commodity_type[i].index()] += inputs.commodity_amounts[i] * amount / output_power * weight_current;

							float weight_input = buffer_weights[inputs.commodity_type[i].index()];
							total_weight += weight_input;
							weight_current += weight_input;
						} else {
							break;
						}
					}
				}
			});
		}
	});
}

float combined_government_stockpile_demand(float army, float navy, float mil_construction, float stockpile_filling) {
	return army + navy + mil_construction + stockpile_filling;
}

float combined_government_stockpile_demand(sys::state& state, dcon::market_id market, dcon::commodity_id commodity) {
	// The amount of effective demand for for all sources of stockpile purchases. Gets the highest of either army+navy demand, or stockpile targets demand
	return combined_government_stockpile_demand(state.world.market_get_army_demand(market, commodity), state.world.market_get_navy_demand(market, commodity), state.world.market_get_government_construction_demand(market, commodity), state.world.market_get_government_stockpile_demand(market, commodity));
}





void get_closest_available_market_states(sys::state& state, std::vector<dcon::state_instance_id>& out_buffer, dcon::nation_id nation_as, dcon::province_id location_from) {
	state.world.nation_for_each_state_control(nation_as, [&](dcon::state_control_id sc) {
		dcon::state_instance_id state_instance = state.world.state_control_get_state(sc);
		out_buffer.push_back(state_instance);
	});
	std::sort(out_buffer.begin(), out_buffer.end(), [&](auto state_instance_a, auto state_instance_b) {
		auto si_a_capital = state.world.state_instance_get_capital(state_instance_a);
		auto si_b_capital = state.world.state_instance_get_capital(state_instance_b);
		float si_b_direct_dist = province::sorting_distance(state, si_b_capital, location_from);
		float si_a_direct_dist = province::sorting_distance(state, si_b_capital, location_from);
		auto st_a_idx = state_instance_a.index();
		auto si_b_idx = state_instance_b.index();
		return (si_b_direct_dist != si_a_direct_dist ? si_a_direct_dist < si_b_direct_dist : st_a_idx < si_b_idx);
	});
}
void get_closest_available_market_states(sys::state& state, dcon::dcon_vv_fat_id<dcon::state_instance_id> out_buffer, dcon::nation_id nation_as, dcon::province_id location_from) {
	state.world.nation_for_each_state_control(nation_as, [&](dcon::state_control_id sc) {
		dcon::state_instance_id state_instance = state.world.state_control_get_state(sc);
		out_buffer.push_back(state_instance);
	});
	std::sort(out_buffer.begin(), out_buffer.end(), [&](auto state_instance_a, auto state_instance_b) {
		auto si_a_capital = state.world.state_instance_get_capital(state_instance_a);
		auto si_b_capital = state.world.state_instance_get_capital(state_instance_b);
		float si_b_direct_dist = province::sorting_distance(state, si_b_capital, location_from);
		float si_a_direct_dist = province::sorting_distance(state, si_a_capital, location_from);
		auto st_a_idx = state_instance_a.index();
		auto si_b_idx = state_instance_b.index();
		return (si_b_direct_dist != si_a_direct_dist ? si_a_direct_dist < si_b_direct_dist : st_a_idx < si_b_idx);
	});

}


consume_stockpile_result consume_single_government_stockpile(sys::state& state, dcon::nation_id state_controller, dcon::state_instance_id stockpile_state, dcon::commodity_id commodity, float amount) {
	auto stockpile_market = state.world.state_instance_get_market_from_local_market(stockpile_state);
	auto current_stockpile = state.world.market_get_government_stockpile(stockpile_market, commodity);
	float to_consume_amount = std::min(amount, current_stockpile); // We may not consume more than exists in the stockpile
	//float divisor = (clamped_req_amount == 0 ? 1.0f : clamped_req_amount);
	float satisfaction = (amount == 0 ? 1.0f : to_consume_amount / amount); // if amount is 0 then full satisfaction, otherwise clamp value to avoid div by zero if stockpile empty
	// Consume it
	economy::subtract_government_stockpile(state, state_controller, stockpile_market, commodity, to_consume_amount);

	return consume_stockpile_result {to_consume_amount, satisfaction};
}



float consume_from_government_stockpiles(sys::state& state, economy::commodity_set& to_consume, std::span<const dcon::state_instance_id> stockpile_states, dcon::province_id location_from, dcon::nation_id nation_as) {
	float required_commodities = 0;
	float consumed_commodities = 0;
	for(uint32_t i = 0; i < to_consume.set_size; i++) {
		if(to_consume.commodity_type[i]) {
			float& required_amount = to_consume.commodity_amounts[i];
			required_commodities += required_amount;
			dcon::commodity_id required_commodity = to_consume.commodity_type[i];
			// Iterate over each stockpile in the preferred order, and consume from them until the required supply is satisfied, or there are no more stockpiles
			for(auto stockpile_state : stockpile_states) {
			// Find out what needs to be consumed from the stockpile, and set the satisfaction. We modify the commodity set over time.
			auto result = consume_single_government_stockpile(state, nation_as, stockpile_state, required_commodity, required_amount);
			required_amount -= result.amount_consumed;
			consumed_commodities += result.amount_consumed;
				// If no more goods are required we can exit early
				if(required_amount <= 0.0f) {
					break;
				}
			}
		} else {
			break;
		}
	}
	// Guard against DBZ if no commodities are required. Must clamp end result to a max of 1.0f as rounding can make it get slightly above it
	float satisfaction = (required_commodities == 0 ? 1.0f : std::min(consumed_commodities / required_commodities, 1.0f));
	return satisfaction;

}


void update_government_stockpile_market_demand_weights(sys::state& state) {

	// This buffer is free during this time
	auto weights_buffer_get = [&](auto nation, dcon::commodity_id com_id) {
		return state.world.nation_get_commodity_float_buffer_1(nation, com_id);
	};
	auto weights_buffer_set = [&](auto nation, dcon::commodity_id com_id, auto val) {
		state.world.nation_set_commodity_float_buffer_1(nation, com_id, val);
	};
	state.world.execute_serial_over_nation([&](auto nations) {
		economy::for_each_commodity_no_money(state, [&](dcon::commodity_id commodity) {
			weights_buffer_set(nations, commodity, ve::fp_vector{ 0.0f });
		});
	});

	// First, set the "raw" weight per market
	state.world.execute_parallel_over_market([&](auto markets) {
		auto states = state.world.market_get_zone_from_local_market(markets);
		auto controllers = state.world.state_instance_get_nation_from_state_control(states);
		auto controller_valid = (controllers != dcon::nation_id{ } && nations::exists(state, controllers));
		economy::for_each_commodity_no_money(state, [&](dcon::commodity_id commodity) {
			auto sat_weight = state.world.market_get_expected_probability_to_buy(markets, commodity) + 0.001f;
			auto price_weight = 1.0f / (state.world.market_get_price(markets, commodity) + 0.001f);
			auto raw_weight = state.world.market_get_supply(markets, commodity) * price_weight * sat_weight;
			state.world.market_set_government_stockpile_demand_weights(markets, commodity, ve::select(controller_valid, raw_weight, 0.0f));

		});
	});
	// Then, accumulate them into a per-nation buffer
	state.world.for_each_market([&](dcon::market_id market) {
		auto state_inst = state.world.market_get_zone_from_local_market(market);
		auto controller = state.world.state_instance_get_nation_from_state_control(state_inst);
		if(controller) {
			economy::for_each_commodity_no_money(state, [&](dcon::commodity_id commodity) {
				float amount = state.world.market_get_government_stockpile_demand_weights(market, commodity);
				weights_buffer_set(controller, commodity, weights_buffer_get(controller, commodity) + amount);
			});
		}
	});

	// Lastly, set percentage weights, so that a nations' controlled markets' weights all add up to 1.0f.
	state.world.execute_parallel_over_market([&](auto markets) {
		auto states = state.world.market_get_zone_from_local_market(markets);
		auto controllers = state.world.state_instance_get_nation_from_state_control(states);
		auto controller_valid = (controllers != dcon::nation_id{ } && nations::exists(state, controllers));
		ve::fp_vector state_count = ve::apply([&](dcon::nation_id nation) {
			return float(state.world.nation_get_state_control(nation).end() - state.world.nation_get_state_control(nation).begin());
		}, controllers);
		economy::for_each_commodity_no_money(state, [&](dcon::commodity_id commodity) {
			auto total_nation_weights = weights_buffer_get(controllers, commodity);
			auto controller_has_weight = (controller_valid && total_nation_weights > 0.0f);
			auto raw_weight = state.world.market_get_government_stockpile_demand_weights(markets, commodity);
			auto equally_split_demand = 1.0f / state_count;
			auto percentage_weight = ve::select(controller_has_weight, raw_weight / total_nation_weights, equally_split_demand);
			percentage_weight = ve::select(controller_valid, percentage_weight, 0.0f);
			state.world.market_set_government_stockpile_demand_weights(markets, commodity, percentage_weight);

		});
	});


}


template<price_estimation price_est, concepts::any_commodity_type com_type>
float estimate_stockpile_total_purchase_cost(const sys::state& state, dcon::nation_id for_nation, const ve::vectorizable_buffer<float, com_type>& goods) {
	auto getter = [&](com_type com_id) -> float {
		return goods.get(com_id);
	};
	return estimate_stockpile_total_purchase_cost<price_est>(state, for_nation, getter);
}

template float estimate_stockpile_total_purchase_cost <price_estimation::theoretical_max, dcon::commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const ve::vectorizable_buffer<float, dcon::commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::theoretical_max, dcon::unit_supply_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const ve::vectorizable_buffer<float, dcon::unit_supply_commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::theoretical_max, dcon::unit_build_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const ve::vectorizable_buffer<float, dcon::unit_build_commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::theoretical_max, dcon::unit_supply_and_build_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const ve::vectorizable_buffer<float, dcon::unit_supply_and_build_commodity_id>& goods);

template float estimate_stockpile_total_purchase_cost <price_estimation::capped_by_availability, dcon::commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const ve::vectorizable_buffer<float, dcon::commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::capped_by_availability, dcon::unit_supply_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const ve::vectorizable_buffer<float, dcon::unit_supply_commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::capped_by_availability, dcon::unit_build_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const ve::vectorizable_buffer<float, dcon::unit_build_commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::capped_by_availability, dcon::unit_supply_and_build_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const ve::vectorizable_buffer<float, dcon::unit_supply_and_build_commodity_id>& goods);


template<price_estimation price_est, concepts::any_commodity_type com_type>
float estimate_stockpile_total_purchase_cost(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, com_type>& goods) {
	auto getter = [&](com_type com_id) -> float {
		return goods[com_id];
	};
	return estimate_stockpile_total_purchase_cost<price_est>(state, for_nation, getter);
}

template float estimate_stockpile_total_purchase_cost <price_estimation::theoretical_max, dcon::commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, dcon::commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::theoretical_max, dcon::unit_supply_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, dcon::unit_supply_commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::theoretical_max, dcon::unit_build_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, dcon::unit_build_commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::theoretical_max, dcon::unit_supply_and_build_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, dcon::unit_supply_and_build_commodity_id>& goods);

template float estimate_stockpile_total_purchase_cost <price_estimation::capped_by_availability, dcon::commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, dcon::commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::capped_by_availability, dcon::unit_supply_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, dcon::unit_supply_commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::capped_by_availability, dcon::unit_build_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, dcon::unit_build_commodity_id>& goods);
template float estimate_stockpile_total_purchase_cost <price_estimation::capped_by_availability, dcon::unit_supply_and_build_commodity_id>
(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, dcon::unit_supply_and_build_commodity_id>& goods);


template<price_estimation price_est, concepts::any_commodity_type com_type>
tagged_vector<float, com_type> estimate_stockpile_purchase_cost_by_commodity(const sys::state& state, dcon::nation_id for_nation, const tagged_vector<float, com_type>& goods) {

	auto for_each_func = [&]<typename F>(F && func) {
		if constexpr(std::is_same_v<com_type, dcon::unit_supply_commodity_id>) {
			state.world.for_each_unit_supply_commodity(func);
		} else if constexpr(std::is_same_v<com_type, dcon::unit_build_commodity_id>) {
			state.world.for_each_unit_build_commodity(func);
		} else if constexpr(std::is_same_v<com_type, dcon::unit_supply_and_build_commodity_id>) {
			state.world.for_each_unit_supply_and_build_commodity(func);
		} else if constexpr(std::is_same_v<com_type, dcon::commodity_id>) {
			economy::for_each_commodity_no_money(state, func);
		} else {
			static_assert(false, "Unsupported functor signature");
		}
	};


	tagged_vector<float, com_type> prices(goods.size());
	for_each_func([&](auto com_id) {
		dcon::commodity_id base_com_id = [&]() {
			if constexpr(std::is_same_v<decltype(com_id), dcon::commodity_id>) {
				return com_id; // We already have the base commodity
			} else {
				return unit_commodity_get_base_commodity(state, com_id);
			}
		}();
		assert(base_com_id);
		state.world.nation_for_each_state_control(for_nation, [&](dcon::state_control_id sc) {
			auto state_inst = state.world.state_control_get_state(sc);
			auto market = state.world.state_instance_get_market_from_local_market(state_inst);
			float goods_desired = goods[com_id];
			prices[com_id] += get_estimated_state_stockpile_purchase_price<price_est>(state, market, base_com_id, goods_desired);
		});
	});
	return prices;
}


float estimate_government_stockpile_filling_spending_before_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto fat_nation = fatten(state.world, nation);
	auto expected_demand = state.world.commodity_make_vectorizable_float_buffer();

	// Slow down demand from reaching stockpile targets just a bit, to keep things stable
	economy::for_each_commodity_no_money(state, [&](dcon::commodity_id com_id) {
		float desired_amount = government_stockpile_desired_commodity_amount(state, nation, com_id);
		float target = state.world.nation_get_stockpile_targets(nation, com_id);
		float demand = desired_amount * stockpile_targets_demand_mult;
		expected_demand.set(com_id, demand);
	});

	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, expected_demand);
	// Scale with how much we think we can afford, or attempt to buy everything if the budget allows
	auto can_afford_mult = (total_expected_price == 0.0f ? 1.0f : std::min(budget / total_expected_price, 1.0f));
	return total_expected_price * can_afford_mult;
}

tagged_vector<float, dcon::commodity_id> estimate_government_stockpile_filling_spending_by_commodity_before_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto fat_nation = fatten(state.world, nation);
	auto expected_demand = tagged_vector<float, dcon::commodity_id>(state.world.commodity_size());

	// Slow down demand from reaching stockpile targets just a bit, to keep things stable
	economy::for_each_commodity_no_money(state, [&](dcon::commodity_id com_id) {
		float desired_amount = government_stockpile_desired_commodity_amount(state, nation, com_id);
		float target = state.world.nation_get_stockpile_targets(nation, com_id);
		float demand = desired_amount * stockpile_targets_demand_mult;
		expected_demand[com_id] = demand;
	});
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, expected_demand);
	auto total_expected_prices = estimate_stockpile_purchase_cost_by_commodity<price_estimation::theoretical_max>(state, nation, expected_demand);
	// Scale with how much we think we can afford, or attempt to buy everything if the budget allows
	auto can_afford_mult = (total_expected_price == 0.0f ? 1.0f : std::min(budget / total_expected_price, 1.0f));
	for(auto& price : total_expected_prices) {
		price = price * can_afford_mult;
	}
	return total_expected_prices;
}
tagged_vector<float, dcon::commodity_id> estimate_government_stockpile_filling_spending_by_commodity_after_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto fat_nation = fatten(state.world, nation);
	auto expected_demand = tagged_vector<float, dcon::commodity_id>(state.world.commodity_size());

	// Slow down demand from reaching stockpile targets just a bit, to keep things stable
	economy::for_each_commodity_no_money(state, [&](dcon::commodity_id com_id) {
		float desired_amount = government_stockpile_desired_commodity_amount(state, nation, com_id);
		float target = state.world.nation_get_stockpile_targets(nation, com_id);
		float demand = desired_amount * stockpile_targets_demand_mult;
		expected_demand[com_id] = demand;
	});
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, expected_demand);
	auto total_expected_prices = estimate_stockpile_purchase_cost_by_commodity<price_estimation::capped_by_availability>(state, nation, expected_demand);
	// Scale with how much we think we can afford, or attempt to buy everything if the budget allows
	auto can_afford_mult = (total_expected_price == 0.0f ? 1.0f : std::min(budget / total_expected_price, 1.0f));
	for(auto& price : total_expected_prices) {
		price = price * can_afford_mult;
	}
	return total_expected_prices;
}
float estimate_government_stockpile_filling_spending_after_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto fat_nation = fatten(state.world, nation);
	auto expected_demand = tagged_vector<float, dcon::commodity_id>(state.world.commodity_size());

	// Slow down demand from reaching stockpile targets just a bit, to keep things stable
	economy::for_each_commodity_no_money(state, [&](dcon::commodity_id com_id) {
		float desired_amount = government_stockpile_desired_commodity_amount(state, nation, com_id);
		float target = state.world.nation_get_stockpile_targets(nation, com_id);
		float demand = desired_amount * stockpile_targets_demand_mult;
		expected_demand[com_id] = demand;
	});
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, expected_demand);
	auto total_expected_prices = estimate_stockpile_purchase_cost_by_commodity<price_estimation::capped_by_availability>(state, nation, expected_demand);
	// Scale with how much we think we can afford, or attempt to buy everything if the budget allows
	auto can_afford_mult = (total_expected_price == 0.0f ? 1.0f : std::min(budget / total_expected_price, 1.0f));
	float total = 0.f;
	for(auto& price : total_expected_prices) {
		total += price * can_afford_mult;
	}
	return total;
}


void estimate_nation_army_and_navy_consumption(const sys::state& state, dcon::nation_id nation, tagged_vector<float, dcon::unit_supply_and_build_commodity_id>& buf_out) {
	auto accumulate_func = [&](dcon::commodity_id com_id, float amount) {
		auto sup_build_com_id = state.world.commodity_get_unit_supply_and_build_commodity(com_id);
		assert(sup_build_com_id);
		buf_out[sup_build_com_id] += amount;
	};
	for(auto a : state.world.nation_get_army_control(nation)) {
		for(auto r : a.get_army().get_army_membership()) {
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::supply>(state, nation, r.get_regiment().id, accumulate_func);
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::reinforcement>(state, nation, r.get_regiment().id, accumulate_func);
		}
	}
	for(auto a : state.world.nation_get_navy_control(nation)) {
		for(auto r : a.get_navy().get_navy_membership()) {
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::supply>(state, nation, r.get_ship().id, accumulate_func);
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::reinforcement>(state, nation, r.get_ship().id, accumulate_func);
		}
	}
}


tagged_vector<float, dcon::unit_supply_and_build_commodity_id> estimate_nation_army_and_navy_consumption(const sys::state& state, dcon::nation_id nation) {
	tagged_vector<float, dcon::unit_supply_and_build_commodity_id> consumption(state.world.unit_supply_and_build_commodity_size());
	estimate_nation_army_and_navy_consumption(state, nation, consumption);
	return consumption;
}

tagged_vector<float, dcon::unit_supply_and_build_commodity_id> estimate_nation_army_consumption(const sys::state& state, dcon::nation_id nation) {
	tagged_vector<float, dcon::unit_supply_and_build_commodity_id> consumption(state.world.unit_supply_and_build_commodity_size());
	auto accumulate_func = [&](dcon::commodity_id com_id, float amount) {
		auto sup_build_com_id = state.world.commodity_get_unit_supply_and_build_commodity(com_id);
		assert(sup_build_com_id);
		consumption[sup_build_com_id] += amount;
	};
	for(auto a : state.world.nation_get_army_control(nation)) {
		for(auto r : a.get_army().get_army_membership()) {
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::supply>(state, nation, r.get_regiment().id, accumulate_func);
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::reinforcement>(state, nation, r.get_regiment().id, accumulate_func);
		}
	}
	return consumption;
}

tagged_vector<float, dcon::unit_supply_and_build_commodity_id> estimate_nation_navy_consumption(const sys::state& state, dcon::nation_id nation) {
	tagged_vector<float, dcon::unit_supply_and_build_commodity_id> consumption(state.world.unit_supply_and_build_commodity_size());
	auto accumulate_func = [&](dcon::commodity_id com_id, float amount) {
		auto sup_build_com_id = state.world.commodity_get_unit_supply_and_build_commodity(com_id);
		assert(sup_build_com_id);
		consumption[sup_build_com_id] += amount;
	};
	for(auto a : state.world.nation_get_navy_control(nation)) {
		for(auto r : a.get_navy().get_navy_membership()) {
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::supply>(state, nation, r.get_ship().id, accumulate_func);
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::reinforcement>(state, nation, r.get_ship().id, accumulate_func);
		}
	}
	return consumption;
}
float estimate_navy_stockpile_spending_before_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto goods_consumption = estimate_nation_navy_consumption(state, nation);
	// We are using both here since the id's we are iterating over is the union of BOTH supply and reinforcement(build) goods
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, goods_consumption);
	float can_afford_mult = (total_expected_price == 0 ? max_navy_required_spend : std::min(budget / total_expected_price, max_navy_required_spend));
	return total_expected_price * can_afford_mult;
}
tagged_vector<float, dcon::unit_supply_and_build_commodity_id> estimate_navy_stockpile_spending_by_commodity_before_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto goods_consumption = estimate_nation_navy_consumption(state, nation);
	// We are using both here since the id's we are iterating over is the union of BOTH supply and reinforcement(build) goods
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, goods_consumption);
	auto total_expected_prices = estimate_stockpile_purchase_cost_by_commodity<price_estimation::theoretical_max>(state, nation, goods_consumption);
	float can_afford_mult = (total_expected_price == 0 ? max_navy_required_spend : std::min(budget / total_expected_price, max_navy_required_spend));
	for(auto& price : total_expected_prices) {
		price = price * can_afford_mult;
	}
	return total_expected_prices;
}
tagged_vector<float, dcon::unit_supply_and_build_commodity_id> estimate_navy_stockpile_spending_by_commodity_after_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto goods_consumption = estimate_nation_navy_consumption(state, nation);
	// We are using both here since the id's we are iterating over is the union of BOTH supply and reinforcement(build) goods
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, goods_consumption);
	auto total_expected_prices = estimate_stockpile_purchase_cost_by_commodity<price_estimation::capped_by_availability>(state, nation, goods_consumption);
	float can_afford_mult = (total_expected_price == 0 ? max_navy_required_spend : std::min(budget / total_expected_price, max_navy_required_spend));
	for(auto& price : total_expected_prices) {
		price = price * can_afford_mult;
	}
	return total_expected_prices;
}
float estimate_navy_stockpile_spending_after_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto goods_consumption = estimate_nation_navy_consumption(state, nation);
	// We are using both here since the id's we are iterating over is the union of BOTH supply and reinforcement(build) goods
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, goods_consumption);
	auto total_expected_prices = estimate_stockpile_purchase_cost_by_commodity<price_estimation::capped_by_availability>(state, nation, goods_consumption);
	float can_afford_mult = (total_expected_price == 0 ? max_navy_required_spend : std::min(budget / total_expected_price, max_navy_required_spend));
	float total = 0.f;
	for(auto& price : total_expected_prices) {
		total += price * can_afford_mult;
	}
	return total;
}

float estimate_army_stockpile_spending_before_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto goods_consumption = estimate_nation_army_consumption(state, nation);
	// We are using both here since the id's we are iterating over is the union of BOTH supply and reinforcement(build) goods
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, goods_consumption);
	float can_afford_mult = (total_expected_price == 0 ? max_army_required_spend : std::min(budget / total_expected_price, max_army_required_spend));
	return total_expected_price * can_afford_mult;
}
tagged_vector<float, dcon::unit_supply_and_build_commodity_id> estimate_army_stockpile_spending_by_commodity_before_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto goods_consumption = estimate_nation_army_consumption(state, nation);
	// We are using both here since the id's we are iterating over is the union of BOTH supply and reinforcement(build) goods
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, goods_consumption);
	auto total_expected_prices = estimate_stockpile_purchase_cost_by_commodity<price_estimation::theoretical_max>(state, nation, goods_consumption);
	float can_afford_mult = (total_expected_price == 0 ? max_army_required_spend : std::min(budget / total_expected_price, max_army_required_spend));
	for(auto& price : total_expected_prices) {
		price = price * can_afford_mult;
	}
	return total_expected_prices;
}
tagged_vector<float, dcon::unit_supply_and_build_commodity_id> estimate_army_stockpile_spending_by_commodity_after_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto goods_consumption = estimate_nation_army_consumption(state, nation);
	// We are using both here since the id's we are iterating over is the union of BOTH supply and reinforcement(build) goods
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, goods_consumption);
	auto total_expected_prices = estimate_stockpile_purchase_cost_by_commodity<price_estimation::capped_by_availability>(state, nation, goods_consumption);
	float can_afford_mult = (total_expected_price == 0 ? max_army_required_spend : std::min(budget / total_expected_price, max_army_required_spend));
	for(auto& price : total_expected_prices) {
		price = price * can_afford_mult;
	}
	return total_expected_prices;
}
float estimate_army_stockpile_spending_after_refund(const sys::state& state, dcon::nation_id nation, float budget) {
	auto goods_consumption = estimate_nation_army_consumption(state, nation);
	// We are using both here since the id's we are iterating over is the union of BOTH supply and reinforcement(build) goods
	float total_expected_price = estimate_stockpile_total_purchase_cost<price_estimation::theoretical_max>(state, nation, goods_consumption);
	auto total_expected_prices = estimate_stockpile_purchase_cost_by_commodity<price_estimation::capped_by_availability>(state, nation, goods_consumption);
	float can_afford_mult = (total_expected_price == 0 ? max_army_required_spend : std::min(budget / total_expected_price, max_army_required_spend));
	float total = 0.f;
	for(auto& price : total_expected_prices) {
		total += price * can_afford_mult;
	}
	return total;
}


total_stockpile_spendings estimate_total_stockpile_spendings_after_refund(const sys::state& state, dcon::nation_id nation_as, float construction_budget, float stockpile_filling_budget, float army_supplies_budget, float navy_supplies_budget) {
	total_stockpile_spendings result{
		.army_stockpile_spendings = estimate_army_stockpile_spending_after_refund(state, nation_as, army_supplies_budget),
		.navy_stockpile_spendings = estimate_navy_stockpile_spending_after_refund(state, nation_as, navy_supplies_budget),
		.construction_spendings = estimate_construction_stockpile_spending_after_refund(state, nation_as, construction_budget),
		.stockpile_filling_spendings = estimate_government_stockpile_filling_spending_after_refund(state, nation_as, stockpile_filling_budget)
	};
	return result;
}
total_stockpile_spendings estimate_total_stockpile_spendings_before_refund(const sys::state& state, dcon::nation_id nation_as, float construction_budget, float stockpile_filling_budget, float army_supplies_budget, float navy_supplies_budget) {
	total_stockpile_spendings result{
		.army_stockpile_spendings = estimate_army_stockpile_spending_before_refund(state, nation_as, army_supplies_budget),
		.navy_stockpile_spendings = estimate_navy_stockpile_spending_before_refund(state, nation_as, navy_supplies_budget),
		.construction_spendings = estimate_construction_stockpile_spending_before_refund(state, nation_as, construction_budget),
		.stockpile_filling_spendings = estimate_government_stockpile_filling_spending_before_refund(state, nation_as, stockpile_filling_budget)
	};
	return result;
}

total_stockpile_spendings_by_commodity estimate_total_stockpile_spendings_by_commodity_after_refund(const sys::state& state, dcon::nation_id nation_as, float construction_budget, float stockpile_filling_budget, float army_supplies_budget, float navy_supplies_budget) {

	total_stockpile_spendings_by_commodity result{
		.army_stockpile_spendings = estimate_army_stockpile_spending_by_commodity_after_refund(state, nation_as, army_supplies_budget),
		.navy_stockpile_spendings = estimate_navy_stockpile_spending_by_commodity_after_refund(state, nation_as, navy_supplies_budget),
		.construction_spendings = estimate_construction_stockpile_spending_by_commodity_after_refund(state, nation_as, construction_budget),
		.stockpile_filling_spendings = estimate_government_stockpile_filling_spending_by_commodity_after_refund(state, nation_as, stockpile_filling_budget)
	};
	return result;
}
total_stockpile_spendings_by_commodity estimate_total_stockpile_spendings_by_commodity_before_refund(const sys::state& state, dcon::nation_id nation_as, float construction_budget, float stockpile_filling_budget, float army_supplies_budget, float navy_supplies_budget) {

	total_stockpile_spendings_by_commodity result{
		.army_stockpile_spendings = estimate_army_stockpile_spending_by_commodity_before_refund(state, nation_as, army_supplies_budget),
		.navy_stockpile_spendings = estimate_navy_stockpile_spending_by_commodity_before_refund(state, nation_as, navy_supplies_budget),
		.construction_spendings = estimate_construction_stockpile_spending_by_commodity_before_refund(state, nation_as, construction_budget),
		.stockpile_filling_spendings = estimate_government_stockpile_filling_spending_by_commodity_before_refund(state, nation_as, stockpile_filling_budget)
	};
	return result;
}


void populate_government_stockpile_demand(sys::state& state) {

	// Nobody should be using this dcon buffer at this time, so we can re-use it.
	auto demand_buffer_set = [&](auto nation, dcon::commodity_id com_id, auto val) {
		state.world.nation_set_commodity_float_buffer_1(nation, com_id, val);
	};
	auto demand_buffer_get = [&](auto nation, dcon::commodity_id com_id) {
		return state.world.nation_get_commodity_float_buffer_1(nation, com_id);
	};

	static auto current_budget = ve::vectorizable_buffer<float, dcon::nation_id>(uint32_t(1));
	static auto expected_total_price = ve::vectorizable_buffer<float, dcon::nation_id>(uint32_t(1));
	{
		static uint32_t old_count = 1;
		auto new_count = state.world.nation_size();
		if (new_count > old_count) {
			current_budget = state.world.nation_make_vectorizable_float_buffer();
			expected_total_price = state.world.nation_make_vectorizable_float_buffer();
			old_count = new_count;
		}
	}
	// Reset buffers and calculate the total stockpile demand per nation
	state.world.execute_serial_over_nation([&](auto ids) {
		auto nations_valid = ve::apply([&](dcon::nation_id nation) {
			return state.world.nation_is_valid(nation) && nations::exists(state, nation);
		}, ids);
		auto base_budget = state.world.nation_get_last_base_budget(ids);
		auto stockpiles_priority = ve::to_float(state.world.nation_get_stockpile_spending(ids)) / 100.f;
		current_budget.set(ids, ve::max(0.f, base_budget * stockpiles_priority));
		expected_total_price.set(ids, 0.0f);
		// Slow down demand from reaching stockpile targets just a bit, to keep things stable
		state.world.for_each_commodity([&](dcon::commodity_id com_id) {
			auto desired_amount = government_stockpile_desired_commodity_amount(state, ids, com_id);
			auto demand = desired_amount * 0.05f;
			demand_buffer_set(ids, com_id, ve::select(nations_valid, demand, ve::fp_vector{ 0.0f }));
		});
	});

	// Calculate the total expected price per nation, when taking into account demand weights in their controlled states.
	// We need to calculate this to be a modifier on demand later
	state.world.execute_serial_over_market([&](auto markets) {
		auto states = state.world.market_get_zone_from_local_market(markets);
		auto controllers = state.world.state_instance_get_nation_from_state_control(states);
		auto nations_valid = ve::apply([&](dcon::nation_id nation) {
			return state.world.nation_is_valid(nation);
		}, controllers);
		economy::for_each_commodity_no_money(state, [&](dcon::commodity_id com_id) {
			auto nations_demand = demand_buffer_get(controllers, com_id);;
			auto expected_stockpile_price = get_estimated_state_stockpile_purchase_price<price_estimation::theoretical_max>(state, markets, com_id, nations_demand);
			ve::apply([&](float expected_price, dcon::nation_id nation, bool valid) {
				if(valid) {
					expected_total_price.set(nation, expected_total_price.get(nation) + expected_price);
				}
			}, expected_stockpile_price, controllers, nations_valid);
		});
	});
	// Calculate the actual amount of demand to apply on each market, depending on the nation budget and how much we are expected to be able to afford
	state.world.execute_serial_over_market([&](auto markets) {
		auto states = state.world.market_get_zone_from_local_market(markets);
		auto controllers = state.world.state_instance_get_nation_from_state_control(states);
		auto controllers_valid = ve::apply([&](dcon::nation_id nation) {
			return state.world.nation_is_valid(nation);
		}, controllers);
		auto total_expected_price = expected_total_price.get(controllers);
		auto nation_budget = current_budget.get(controllers);
		auto can_afford_mult = ve::select(total_expected_price == 0, 1.0f, ve::min(nation_budget / total_expected_price, 1.0f));
		economy::for_each_commodity_no_money(state, [&](dcon::commodity_id com_id) {
			auto percentage_weight = state.world.market_get_government_stockpile_demand_weights(markets, com_id);
			auto total_demand = demand_buffer_get(controllers, com_id);
			auto can_purchase = total_demand * percentage_weight * can_afford_mult;
			state.world.market_set_government_stockpile_demand(markets, com_id, ve::select(controllers_valid, can_purchase, 0.0f));
		});
	});
}

void presimulate(sys::state& state) {
	// set control to something reasonable to kickstart national economy
	state.world.execute_serial_over_province([&](auto pids){
		state.world.province_set_control_ratio(pids, 0.5f);
		state.world.province_set_control_scale(pids, state.world.province_get_demographics(pids, demographics::total) * 0.5f);
	});
	// economic updates without construction
#ifdef NDEBUG
	uint32_t steps = uint32_t(state.defines.alice_economy_presim_days);
#else
	uint32_t steps = 2;
#endif
	for(uint32_t i = 0; i < steps; i++) {
		float presim_completion = float(i) / float(steps);
		float employment_gradient_mult = 300.0f - 299.f * presim_completion;
		update_employment(state, true, employment_gradient_mult);
		daily_update(state, true, std::min(1.f, 2.f * (float)i / (float)steps), i - steps);
		ai::update_budget(state, true);
	}
}

bool has_building(sys::state const& state, dcon::state_instance_id si, dcon::factory_type_id fac) {
	auto sdef = state.world.state_instance_get_definition(si);
	auto owner = state.world.state_instance_get_nation_from_state_ownership(si);
	for(auto p : state.world.state_definition_get_abstract_state_membership(sdef)) {
		if(p.get_province().get_nation_from_province_ownership() == owner) {
			for(auto b : p.get_province().get_factory_location()) {
				if(b.get_factory().get_building_type() == fac)
					return true;
			}
		}
	}
	return false;
}

bool is_bankrupt_debtor_to(sys::state& state, dcon::nation_id debt_holder, dcon::nation_id debtor) {
	return state.world.nation_get_is_bankrupt(debt_holder) &&
		state.world.unilateral_relationship_get_owns_debt_of(
				state.world.get_unilateral_relationship_by_unilateral_pair(debtor, debt_holder)) > 0.1f;
}

bool nation_is_constructing_factories(sys::state& state, dcon::nation_id n) {
	auto rng = state.world.nation_get_factory_construction(n);
	return rng.begin() != rng.end();
}

bool factory_is_closed(sys::state const& state, dcon::factory_id f) {
	auto basic_scale = state.world.factory_get_primary_employment(f) + state.world.factory_get_unqualified_employment(f);
	if(basic_scale < factory_closed_threshold) {
		return true;
	}
	return false;
}

bool nation_has_closed_factories(sys::state& state, dcon::nation_id n) { // TODO - should be "good" now
	auto nation_fat = dcon::fatten(state.world, n);
	for(auto prov_owner : nation_fat.get_province_ownership()) {
		auto prov = prov_owner.get_province();
		for(auto factloc : prov.get_factory_location()) {
			if(factory_is_closed(state, factloc.get_factory())) {
				return true;
			}
		}
	}
	return false;
}

// Check if source gives trade rights to target. Includes derived rights from sphere/overlord
dcon::unilateral_relationship_id nation_gives_free_trade_rights(sys::state& state, dcon::nation_id source, dcon::nation_id target) {

	auto market_leader_target = nations::get_market_leader(state, target);
	auto market_leader_source = nations::get_market_leader(state, source);
	dcon::unilateral_relationship_id source_tariffs_rel;
	if(market_leader_target == market_leader_source) {
		source_tariffs_rel = state.world.get_unilateral_relationship_by_unilateral_pair(target, source);
	}
	else {
		source_tariffs_rel = state.world.get_unilateral_relationship_by_unilateral_pair(market_leader_target, market_leader_source);
	}
	if(source_tariffs_rel) {
		auto enddt = state.world.unilateral_relationship_get_no_tariffs_until(source_tariffs_rel);
		// Enddt empty signalises revoken agreement
		// Enddt > cur_date signalises that the agreement can't be broken
		if(enddt) {
			return source_tariffs_rel;
		}
	}
	return dcon::unilateral_relationship_id{};
}
// Check if source gives trade rights to target. Only include direct relationship
dcon::unilateral_relationship_id nation_gives_direct_free_trade_rights(sys::state& state, dcon::nation_id source, dcon::nation_id target) {
	auto source_tariffs_rel = state.world.get_unilateral_relationship_by_unilateral_pair(target, source);
	if(source_tariffs_rel) {
		auto enddt = state.world.unilateral_relationship_get_no_tariffs_until(source_tariffs_rel);
		// Enddt empty signalises revoken agreement
		// Enddt > cur_date signalises that the agreement can't be broken
		if(enddt) {
			return source_tariffs_rel;
		}
	}
	return dcon::unilateral_relationship_id{};
}

void update_yesterday_govt_stockpiles_cache(sys::state& state) {
	state.world.execute_parallel_over_nation([&](auto nations) {
		for_each_commodity_no_money(state, [&](dcon::commodity_id com_id) {
			auto to_apply = state.world.nation_get_total_stockpiles(nations, com_id);
			state.world.nation_set_yesterday_total_stockpiles(nations, com_id, to_apply);
		});
	});
}


void initialize(sys::state& state) {
	reset_foreign_settlement(state);
	reset_admin_wage_buffer(state);
	initialize_artisan_distribution(state);

	state.world.for_each_commodity([&](dcon::commodity_id c) {
		state.world.execute_serial_over_market([&](auto markets) {
			state.world.market_set_price(markets, c, state.world.commodity_get_cost(c));
			state.world.market_set_price_confidence(markets, c, 1.f);

			state.world.market_set_aggregated_demand_history(markets, c, ve::fp_vector{});
			state.world.market_set_aggregated_supply_history(markets, c, ve::fp_vector{});
			state.world.market_set_demand(markets, c, ve::fp_vector{});
			state.world.market_set_supply(markets, c, ve::fp_vector{});
			state.world.market_set_consumption(markets, c, ve::fp_vector{});
		});

		auto fc = fatten(state.world, c);

		for(uint32_t i = 0; i < price_history_length; ++i) {
			fc.set_price_record(i, fc.get_cost());
		}
		// fc.set_global_market_pool();
	});

	services::reset_demand(state);
	services::reset_supply(state);
	services::reset_price(state);

	/*
	auto savings_buffer = state.world.pop_type_make_vectorizable_float_buffer();
	state.world.for_each_pop_type([&](dcon::pop_type_id t) {
		auto ft = fatten(state.world, t);
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			savings_buffer.get(t) +=
				state.world.commodity_get_is_available_from_start(c)
				?
				state.world.commodity_get_cost(c) * ft.get_life_needs(c)
				+ 0.5f * state.world.commodity_get_cost(c) * ft.get_everyday_needs(c)
				: 0.0f;
		});
		auto strata = (ft.get_strata() * 2) + 1;
		savings_buffer.get(t) *= strata;
	});
	*/


	auto expected_savings = expected_savings_per_capita;

	state.world.for_each_pop([&](dcon::pop_id p) {
		auto fp = fatten(state.world, p);
		state.world.pop_set_satisfaction(p, 0.4f);
		fp.set_savings(fp.get_size() * expected_savings);
	});

	sanity_check(state);

	auto csize = state.world.commodity_size();

	std::vector<float> rgo_efficiency_inputs_amount;
	rgo_efficiency_inputs_amount.resize(csize + 1);
	std::vector<int> rgo_efficiency_inputs_count;
	rgo_efficiency_inputs_count.resize(csize + 1);

	state.world.for_each_factory_type([&](dcon::factory_type_id ftid) {
		auto& e_inputs = state.world.factory_type_get_efficiency_inputs(ftid);
		for(uint32_t i = 0; i < e_inputs.set_size; i++) {
			if(e_inputs.commodity_type[i]) {
				rgo_efficiency_inputs_amount[e_inputs.commodity_type[i].index()] +=
					e_inputs.commodity_amounts[i];
				rgo_efficiency_inputs_count[e_inputs.commodity_type[i].index()] += 1;
			}
		}
	});

	// find the two most common efficiency inputs (usually, cement and machine parts)
	// TODO: add modding support to overwrite this generation

	int most_common_index = -1;
	int second_most_common_index = -1;
	int third_most_common_index = -1;
	int most_common_count = -1;
	int second_most_common_count = -1;
	int third_most_common_count = -1;

	for(size_t i = 0; i < rgo_efficiency_inputs_amount.size(); i++) {
		if(rgo_efficiency_inputs_count[i] >= most_common_count) {
			third_most_common_index = second_most_common_index;
			third_most_common_count = second_most_common_count;

			second_most_common_index = most_common_index;
			second_most_common_count = most_common_count;

			most_common_index = int(i);
			most_common_count = rgo_efficiency_inputs_count[i];
		} else if(rgo_efficiency_inputs_count[i] >= second_most_common_count) {
			third_most_common_index = second_most_common_index;
			third_most_common_count = second_most_common_count;

			second_most_common_index = int(i);
			second_most_common_count = rgo_efficiency_inputs_count[i];
		} else if(rgo_efficiency_inputs_count[i] >= third_most_common_count) {
			third_most_common_index = int(i);
			third_most_common_count = rgo_efficiency_inputs_count[i];
		}
	}

	// generate commodity set:
	economy::commodity_set base_rgo_e_inputs { };

	if(most_common_count > 0 && most_common_index != -1) {
		base_rgo_e_inputs.commodity_type[0] = dcon::commodity_id{ dcon::commodity_id::value_base_t(most_common_index) };
		base_rgo_e_inputs.commodity_amounts[0] =
			rgo_efficiency_inputs_amount[most_common_index]
			/ (float)most_common_count;
	}
	if(second_most_common_count > 0 && second_most_common_index != -1) {
		base_rgo_e_inputs.commodity_type[1] = dcon::commodity_id{ dcon::commodity_id::value_base_t(second_most_common_index) };
		base_rgo_e_inputs.commodity_amounts[1] =
			rgo_efficiency_inputs_amount[second_most_common_index]
			/ (float)second_most_common_count;
	}

	if(third_most_common_count > 0 && third_most_common_index != -1) {
		base_rgo_e_inputs.commodity_type[2] = dcon::commodity_id{ dcon::commodity_id::value_base_t(third_most_common_index) };
		base_rgo_e_inputs.commodity_amounts[2] =
			rgo_efficiency_inputs_amount[third_most_common_index]
			/ (float)third_most_common_count;
	}

	state.world.for_each_commodity([&](dcon::commodity_id cid) {
		if (state.world.commodity_get_rgo_efficiency_inputs_are_defined_in_content(cid)) return;
		auto & data = state.world.commodity_get_rgo_efficiency_inputs(cid);
		for(uint32_t i = 0; i < base_rgo_e_inputs.set_size; i++) {
			data.commodity_amounts[i] = base_rgo_e_inputs.commodity_amounts[i];
			data.commodity_type[i] = base_rgo_e_inputs.commodity_type[i];
		}
	});

	state.world.for_each_factory([&](dcon::factory_id f) {
		auto ff = fatten(state.world, f);
		ff.set_unqualified_employment(ff.get_size() * 0.04f);
		ff.set_primary_employment(0.f);
	});

	// learn some weights for rgo from initial territories:
	std::vector<std::vector<float>> per_climate_distribution_buffer(state.world.modifier_size() + 1, std::vector<float>(csize + 1, 0.f));
	std::vector<std::vector<float>> per_terrain_distribution_buffer(state.world.modifier_size() + 1, std::vector<float>(csize + 1, 0.f));
	std::vector<std::vector<float>> per_continent_distribution_buffer(state.world.modifier_size() + 1, std::vector<float>(csize + 1, 0.f));

	// init the map for climates
	province::for_each_land_province(state, [&](dcon::province_id p) {
		auto fp = fatten(state.world, p);
		dcon::commodity_id main_trade_good = state.world.province_get_rgo(p);
		dcon::modifier_id climate = fp.get_climate();
		dcon::modifier_id terrain = fp.get_terrain();
		dcon::modifier_id continent = fp.get_continent();
		if(main_trade_good) {
			per_climate_distribution_buffer[climate.value][main_trade_good.index()] += 1.f;
			per_terrain_distribution_buffer[terrain.value][main_trade_good.index()] += 1.f;
			per_continent_distribution_buffer[continent.value][main_trade_good.index()] += 1.f;
		}
	});

	// normalisation
	for(uint32_t i = 0; i < uint32_t(state.world.modifier_size()); i++) {
		float climate_sum = 0.f;
		float terrain_sum = 0.f;
		float continent_sum = 0.f;
		for(uint32_t j = 0; j < csize; j++) {
			climate_sum += per_climate_distribution_buffer[i][j];
			terrain_sum += per_terrain_distribution_buffer[i][j];
			continent_sum += per_continent_distribution_buffer[i][j];
		}
		for(uint32_t j = 0; j < csize; j++) {
			per_climate_distribution_buffer[i][j] *= climate_sum == 0.f ? 1.f : 1.f / climate_sum;
			per_terrain_distribution_buffer[i][j] *= terrain_sum == 0.f ? 1.f : 1.f / terrain_sum;
			per_continent_distribution_buffer[i][j] *= continent_sum == 0.f ? 1.f : 1.f / continent_sum;
		}
	}

	if(state.defines.alice_rgo_generate_distribution > 0.0f) {
		province::for_each_land_province(state, [&](dcon::province_id p) {
			/*
			Here we set up initial distribution of "mine" and "farm rgos"
			Max total potential size of "farm" rgos is limited by local province area.
			Initial size might be reduced depending on population.

			"Major mines" are defined as main rgo, they add a fixed amount of initial size
			"Secondary mines" add amount calculated from distribution and local population
			*/


			

			auto fp = fatten(state.world, p);
			//max size of exploitable land:
			auto max_agriculture_size = std::ceil(100.f * state.map_state.map_data.province_area_km2[province::to_map_id(p)]);
			// currently exploited land
			float pop_amount = 0.0f;
			for(auto pt : state.world.in_pop_type) {
				if(pt == state.culture_definitions.slaves) {
					pop_amount += state.world.province_get_demographics(p, demographics::to_key(state, state.culture_definitions.slaves));
				} else if(pt.get_is_paid_rgo_worker()) {
					pop_amount += state.world.province_get_demographics(p, demographics::to_key(state, pt));
				}
			}
			fp.set_rgo_base_size(max_agriculture_size);

			if(state.world.province_get_rgo_was_set_during_scenario_creation(p)) {
				return;
			}

			dcon::modifier_id climate = fp.get_climate();
			dcon::modifier_id terrain = fp.get_terrain();
			dcon::modifier_id continent = fp.get_continent();

			state.world.for_each_commodity([&](dcon::commodity_id c) {
				fp.set_rgo_target_employment(c, 0.f);
				state.world.province_set_rgo_base_efficiency(p, c, 1.f);
			});

			static std::vector<float> true_distribution;
			true_distribution.resize(state.world.commodity_size());

			float total = 0.f;
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				float climate_d = per_climate_distribution_buffer[climate.value][c.index()];
				float terrain_d = per_terrain_distribution_buffer[terrain.value][c.index()];
				float continent_d = per_continent_distribution_buffer[continent.value][c.index()];
				float current = (climate_d + terrain_d) * (climate_d + terrain_d) * continent_d;
				true_distribution[c.index()] = current;
				total += current;
			});

			// remove continental restriction if failed:
			if(total == 0.f) {
				state.world.for_each_commodity([&](dcon::commodity_id c) {
					float climate_d = per_climate_distribution_buffer[climate.value][c.index()];
					float terrain_d = per_terrain_distribution_buffer[terrain.value][c.index()];
					float current = (climate_d + terrain_d) * (climate_d + terrain_d);
					true_distribution[c.index()] = current;
					total += current;
				});
			}

			// make it into uniform distrubution on available goods then...
			if(total == 0.f) {
				state.world.for_each_commodity([&](dcon::commodity_id c) {
					if(state.world.commodity_get_money_rgo(c)) {
						return;
					}
					if(!state.world.commodity_get_is_available_from_start(c)) {
						return;
					}
					float current = 1.f;
					true_distribution[c.index()] = current;
					total += current;
				});
			}

			auto main_rgo = state.world.province_get_rgo(p);
			if(main_rgo) {
				auto main_rgo_score = total * 0.5f;
				if(total <= 0.f)
					main_rgo_score = 1.f;
				true_distribution[main_rgo.id.index()] += main_rgo_score;
				total = total + main_rgo_score;
			}

			assert(total > 0.f);

			auto non_zero_count = 1.f;

			state.world.for_each_commodity([&](dcon::commodity_id c) {
				assert(std::isfinite(total));
				// if everything had failed for some reason, then assume 0 distribution: main rgo is still active
				if(total == 0.f) {
					true_distribution[c.index()] = 0.f;
				} else {
					true_distribution[c.index()] /= total;
					non_zero_count += 1.f;
				}
			});

			// distribution of rgo land per good
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				assert(std::isfinite(true_distribution[c.index()]));
				auto major_mine_base_max_size = state.defines.alice_base_rgo_employment_bonus * 300'000.f;
				auto secondary_mine_base_max_size = state.defines.alice_base_rgo_employment_bonus * 50'000.f;

				auto max_size = 0.f;
				auto efficiency = (0.2f + 5.f * true_distribution[c.index()]);
				if(state.world.commodity_get_is_mine(c)) {
					if(main_rgo == c) {
						max_size += major_mine_base_max_size;
						efficiency += state.defines.alice_base_rgo_efficiency_bonus;
					}
					max_size += secondary_mine_base_max_size * true_distribution[c.index()];
				} else {
					max_size = max_agriculture_size;
				}

				auto actual_size = std::min(max_size, (10000.f + pop_amount * 1.f) * true_distribution[c.index()]);

				if(actual_size > state.defines.alice_secondary_rgos_min_employment || main_rgo == c) {
					state.world.province_set_rgo_size(p, c,
						state.world.province_get_rgo_size(p, c) + actual_size
					);
					state.world.province_set_rgo_potential(p, c,
						state.world.province_get_rgo_potential(p, c) + max_size
					);
					state.world.province_set_rgo_efficiency(p, c, 1.f);
					state.world.province_set_rgo_max_efficiency(p, c, 1.f);
					auto base_output = state.world.commodity_get_rgo_amount(c);
					state.world.province_set_rgo_target_employment(p, c, (main_rgo == c && base_output > 0) ? pop_amount : 0.f);
					state.world.province_set_rgo_base_efficiency(p, c, state.world.province_get_rgo_base_efficiency(p, c) + efficiency);

					auto area = state.world.province_get_state_membership(p);
					if(area) {
						// Check that it is not uncolonized and it does belong to a state instance
						auto market = state.world.state_instance_get_market_from_local_market(area);
						state.world.market_set_stockpile(market, c, state.world.market_get_stockpile(market, c) + 1.f + efficiency * actual_size / 10'000.f);
					}

				}
			});

			// add a trickle of money rgo everywhere to produce a source of inflation
			state.world.province_set_rgo_size(p, economy::money, state.world.province_get_rgo_size(p, economy::money) + base_gold_rgo_size);
			state.world.province_set_rgo_potential(p, economy::money, state.world.province_get_rgo_size(p, economy::money) + base_gold_rgo_potential);
			state.world.province_set_rgo_efficiency(p, economy::money, 1.f);
			state.world.province_set_rgo_max_efficiency(p, economy::money, 1.f);
		});
	}

	state.world.for_each_nation([&](dcon::nation_id n) {
		auto fn = fatten(state.world, n);
		fn.set_administrative_spending(int8_t(35));
		fn.set_military_spending(int8_t(60));
		fn.set_education_spending(int8_t(100));
		fn.set_social_spending(int8_t(100));
		fn.set_land_spending(int8_t(100));
		fn.set_land_supply_consumption(int8_t(100));
		fn.set_land_reinforcement_consumption(int8_t(100));
		fn.set_army_construction_consumption(int8_t(100));
		fn.set_navy_construction_consumption(int8_t(100));
		fn.set_factory_construction_consumption(int8_t(100));
		fn.set_building_construction_consumption(int8_t(100));


		fn.set_naval_spending(int8_t(100));
		fn.set_naval_supply_consumption(int8_t(100));
		fn.set_naval_reinforcement_consumption(int8_t(100));


		fn.set_construction_spending(int8_t(100));
		fn.set_overseas_spending(int8_t(100));

		fn.set_poor_tax(int8_t(75));
		fn.set_middle_tax(int8_t(75));
		fn.set_rich_tax(int8_t(75));

		fn.set_spending_level(1.0f);
	});

	state.world.for_each_market([&](dcon::market_id n) {
		initialize_needs_weights(state, n);
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			state.world.market_set_expected_probability_to_buy(n, c, 0.0f);
			state.world.market_set_actual_probability_to_buy(n, c, 0.0f);
			state.world.market_set_expected_probability_to_sell(n, c, 0.0f);
			state.world.market_set_actual_probability_to_sell(n, c, 0.0f);
		});
	});

	province::ve_for_each_land_province(state, [&](auto ids) {
		for(int32_t i = 0; i < labor::total; i++) {
			state.world.province_set_labor_price(ids, i, initial_labor_price);
		}
	});

	update_employment(state, true, 1.f);

	update_government_stockpile_market_demand_weights(state);

	populate_army_consumption(state);
	populate_navy_consumption(state);
	populate_government_stockpile_demand(state);
	populate_government_construction_consumption(state);

	state.world.for_each_nation([&](dcon::nation_id n) {
		state.world.nation_set_treasury(n, 1000.f);
	});


	// civilian ports
	state.world.for_each_province([&](auto pid) {
		if(state.world.province_get_is_coast(pid)) {
			auto naval_base_level = state.world.province_get_building_level(pid, (uint8_t)(economy::province_building_type::naval_base));
			auto population = state.world.province_get_demographics(pid, demographics::total);
			state.world.province_set_advanced_province_building_max_private_size(
				pid,
				advanced_province_buildings::list::civilian_ports,
				naval_base_level * 25000.f + population * 0.0001f + 100.f
			);
		}
	});

	state.world.for_each_province([&](auto pid) {
		auto starting_urban_population_proxy =
			state.world.province_get_demographics(pid, demographics::literacy) * 0.3f
			+ state.world.province_get_demographics(pid, demographics::to_key(state, state.culture_definitions.artisans)) * 2.f;

		state.world.province_set_advanced_province_building_max_private_size(
			pid,
			advanced_province_buildings::list::local_cities_and_towns,
			starting_urban_population_proxy
		);

	});
}

float sphere_leader_share_factor(sys::state& state, dcon::nation_id sphere_leader, dcon::nation_id sphere_member) {
	/*
	Share factor : If the nation is a civ and is a secondary power start with define : SECOND_RANK_BASE_SHARE_FACTOR, and
	otherwise start with define : CIV_BASE_SHARE_FACTOR.Also calculate the sphere owner's foreign investment in the nation as a
	fraction of the total foreign investment in the nation (I believe that this is treated as zero if there is no foreign
	investment at all). The share factor is (1 - base share factor) x sphere owner investment fraction + base share factor. For
	uncivs, the share factor is simply equal to define:UNCIV_BASE_SHARE_FACTOR (so 1, by default). If a nation isn't in a sphere,
	we let the share factor be 0 if it needs to be used in any other calculation.
	*/
	if(state.world.nation_get_is_civilized(sphere_member)) {
		float base = state.world.nation_get_rank(sphere_member) <= state.defines.colonial_rank
			? state.defines.second_rank_base_share_factor
			: state.defines.civ_base_share_factor;
		auto const ul = state.world.get_unilateral_relationship_by_unilateral_pair(sphere_member, sphere_leader);
		float sl_investment = state.world.unilateral_relationship_get_foreign_investment(ul);
		float total_investment = nations::get_foreign_investment(state, sphere_member);
		float investment_fraction = total_investment > 0.0001f ? sl_investment / total_investment : 0.0f;
		return base + (1.0f - base) * investment_fraction;
	} else {
		return state.defines.unciv_base_share_factor;
	}
}


void update_factory_triggered_modifiers(sys::state& state) {
	state.world.for_each_factory([&](dcon::factory_id f) {
		auto fac_type = fatten(state.world, state.world.factory_get_building_type(f));
		float sum = 0.0f;
		auto prov = state.world.factory_get_province_from_factory_location(f);
		auto pstate = state.world.province_get_state_membership(prov);
		auto powner = state.world.province_get_nation_from_province_ownership(prov);

		if(powner && pstate) {
			for(auto bonus : fac_type.get_factory_bonuses()) {
				if(bonus.trigger && trigger::evaluate(state, bonus.trigger, trigger::to_generic(pstate), trigger::to_generic(powner), 0)) {
					sum -= bonus.amount;
				}
			}
		}

		state.world.factory_set_triggered_modifiers(f, sum);
	});
}

float subsistence_size(sys::state const& state, dcon::province_id p) {
	auto rgo_ownership = state.world.province_get_landowners_share(p) + state.world.province_get_capitalists_share(p);
	return state.world.province_get_rgo_base_size(p) * (1.f - rgo_ownership);
}

float subsistence_max_pseudoemployment(sys::state& state, dcon::province_id p) {
	return subsistence_size(state, p) * 1.1f;
}

void update_local_subsistence_factor(sys::state& state) {
	province::ve_for_each_land_province(state, [&](auto ids) {
		auto quality = (ve::to_float(state.world.province_get_life_rating(ids)) - 10.f) / 10.f;
		quality = ve::max(quality, 0.f) + 0.01f;
		auto score = (subsistence_factor * quality) + subsistence_score_life * 0.9f;
		state.world.province_set_subsistence_score(ids, score);
	});
}


void update_land_ownership(sys::state& state) {
	province::ve_for_each_land_province(state, [&](auto ids) {
		auto local_states = state.world.province_get_state_membership(ids);
		auto weight_population =
			state.world.state_instance_get_demographics(local_states, demographics::to_key(state, state.culture_definitions.farmers))
			+ state.world.state_instance_get_demographics(local_states, demographics::to_key(state, state.culture_definitions.laborers));
		auto weight_capitalists = weight_population / 50.f
			+ state.world.state_instance_get_demographics(local_states, demographics::to_key(state, state.culture_definitions.capitalists)) * 200.f;
		auto weight_aristocracy = weight_population / 50.f
			+ state.world.state_instance_get_demographics(local_states, demographics::to_key(state, state.culture_definitions.aristocrat)) * 200.f
			+ state.world.state_instance_get_demographics(local_states, demographics::to_key(state, state.culture_definitions.slaves));
		auto total = weight_aristocracy + weight_capitalists + weight_population + 1.0f;
		state.world.province_set_landowners_share(ids, weight_aristocracy / total);
		state.world.province_set_capitalists_share(ids, weight_capitalists / total);
	});
}

int32_t factory_priority(sys::state const& state, dcon::factory_id f) {
	return (state.world.factory_get_priority_low(f) ? 1 : 0) + (state.world.factory_get_priority_high(f) ? 2 : 0);
}
void set_factory_priority(sys::state& state, dcon::factory_id f, int32_t priority) {
	state.world.factory_set_priority_high(f, priority >= 2);
	state.world.factory_set_priority_low(f, (priority & 1) != 0);
}
bool factory_is_profitable(sys::state const& state, dcon::factory_id f) {
	return state.world.factory_get_unprofitable(f) == false || state.world.factory_get_subsidized(f);
}

struct commodity_profit_holder {
	float profit = 0.0f;
	dcon::commodity_id c;
};

float factory_unqualified_employment(sys::state const& state, dcon::factory_id f) {
	auto pid = state.world.factory_get_province_from_factory_location(f);
	auto employment = state.world.factory_get_unqualified_employment(f)
		* state.world.province_get_labor_actual_probability_to_buy(pid, labor::no_education);
	return employment;
}
float factory_primary_employment(sys::state const& state, dcon::factory_id f) {
	auto pid = state.world.factory_get_province_from_factory_location(f);
	auto primary_employment = state.world.factory_get_primary_employment(f)
		* state.world.province_get_labor_actual_probability_to_buy(pid, labor::basic_education);
	return primary_employment;
}
float factory_secondary_employment(sys::state const& state, dcon::factory_id f) {
	auto pid = state.world.factory_get_province_from_factory_location(f);
	auto secondary_employment = state.world.factory_get_secondary_employment(f)
		* state.world.province_get_labor_actual_probability_to_buy(pid, labor::high_education);
	return secondary_employment;
}

float factory_total_employment(sys::state const& state, dcon::factory_id f) {
	auto pid = state.world.factory_get_province_from_factory_location(f);
	return (
		state.world.factory_get_unqualified_employment(f)
		* state.world.province_get_labor_actual_probability_to_buy(pid, labor::no_education)
		+
		state.world.factory_get_primary_employment(f)
		* state.world.province_get_labor_actual_probability_to_buy(pid, labor::basic_education)
		+
		state.world.factory_get_secondary_employment(f)
		* state.world.province_get_labor_actual_probability_to_buy(pid, labor::high_education)
	);
}





void update_pops_employment(sys::state& state) {
	province::ve_parallel_for_each_land_province(state, [&](auto pids) {
		auto nation = state.world.province_get_nation_from_province_ownership(pids);
		// calculate total pops employment:

		auto no_education = state.world.province_get_labor_actual_probability_to_sell(pids, labor::no_education);
		auto basic_education = state.world.province_get_labor_actual_probability_to_sell(pids, labor::basic_education); // craftsmen
		auto high_education = state.world.province_get_labor_actual_probability_to_sell(pids, labor::high_education); // clerks, clergy and bureaucrats
		auto guild_education = state.world.province_get_labor_actual_probability_to_sell(pids, labor::guild_education); // artisans
		auto high_education_and_accepted = state.world.province_get_labor_actual_probability_to_sell(pids, labor::high_education_and_accepted); // clerks, clergy and bureaucrats of accepted culture

		auto rgo_workers_employment =
			state.world.province_get_pop_labor_distribution(pids, pop_labor::rgo_worker_no_education)
			* no_education;

		auto primary_workers_employment =
			state.world.province_get_pop_labor_distribution(pids, pop_labor::primary_no_education)
			* no_education
			+
			state.world.province_get_pop_labor_distribution(pids, pop_labor::primary_basic_education)
			* basic_education;

		auto high_not_accepted_workers_employment =
			state.world.province_get_pop_labor_distribution(pids, pop_labor::high_education_not_accepted_no_education)
			* no_education
			+
			state.world.province_get_pop_labor_distribution(pids, pop_labor::high_education_not_accepted_basic_education)
			* basic_education
			+
			state.world.province_get_pop_labor_distribution(pids, pop_labor::high_education_not_accepted_high_education)
			* high_education;

		auto high_accepted_workers_employment =
			state.world.province_get_pop_labor_distribution(pids, pop_labor::high_education_accepted_no_education)
			* no_education
			+
			state.world.province_get_pop_labor_distribution(pids, pop_labor::high_education_accepted_basic_education)
			* basic_education
			+
			state.world.province_get_pop_labor_distribution(pids, pop_labor::high_education_accepted_high_education)
			* high_education
			+
			state.world.province_get_pop_labor_distribution(pids, pop_labor::high_education_accepted_high_education_accepted)
			* high_education_and_accepted;


		ve::apply([&](dcon::province_id p, dcon::nation_id n, float rgo, float primary, float high, float high_accepted) {
			auto subsistence_employment = 0.f;
			for(auto pop_location : state.world.province_get_pop_location(p)) {
				auto pop = pop_location.get_pop();

				auto accepted = state.world.nation_get_accepted_cultures(n, pop.get_culture())
					|| state.world.nation_get_primary_culture(n) == pop.get_culture();

				if(pop.get_poptype() == state.culture_definitions.slaves) {
					pop_demographics::set_raw_employment(state, pop, rgo);
					subsistence_employment += pop.get_size() * (1.f - rgo);
				} else if(pop.get_poptype().get_is_paid_rgo_worker()) {
					pop_demographics::set_raw_employment(state, pop, rgo);
					subsistence_employment += pop.get_size() * (1.f - rgo);
				} else if(pop.get_poptype() == state.culture_definitions.primary_factory_worker) {
					pop_demographics::set_raw_employment(state, pop, primary);
					subsistence_employment += pop.get_size() * (1.f - primary);
				} else if(pop.get_poptype() == state.culture_definitions.secondary_factory_worker) {
					if(accepted) {
						pop_demographics::set_raw_employment(state, pop, high_accepted);
						subsistence_employment += pop.get_size() * (1.f - high_accepted);
					} else {
						pop_demographics::set_raw_employment(state, pop, high);
						subsistence_employment += pop.get_size() * (1.f - high);
					}
				} else if(pop.get_poptype() == state.culture_definitions.bureaucrat) {
					if(accepted) {
						pop_demographics::set_raw_employment(state, pop, high_accepted);
						subsistence_employment += pop.get_size() * (1.f - high_accepted);
					} else {
						pop_demographics::set_raw_employment(state, pop, high);
						subsistence_employment += pop.get_size() * (1.f - high);
					}
				} else if(pop.get_poptype() == state.culture_definitions.clergy) {
					if(accepted) {
						pop_demographics::set_raw_employment(state, pop, high_accepted);
						subsistence_employment += pop.get_size() * (1.f - high_accepted);
					} else {
						pop_demographics::set_raw_employment(state, pop, high);
						subsistence_employment += pop.get_size() * (1.f - high);
					}
				}
			}
			state.world.province_set_subsistence_employment(
				p,
				std::max(
					0.f,
					std::min(
						subsistence_employment,
						subsistence_max_pseudoemployment(state, p)
					)
				)
			);
		}, pids, nation, rgo_workers_employment, primary_workers_employment, high_not_accepted_workers_employment, high_accepted_workers_employment);
	});
}

float convex_function(float x) {
	return 1.f - (1.f - x) * (1.f - x);
}



void populate_army_consumption(sys::state& state) {
	static auto current_budget = ve::vectorizable_buffer<float, dcon::nation_id>(uint32_t(1));
	static auto expected_total_price = ve::vectorizable_buffer<float, dcon::nation_id>(uint32_t(1));
	{
		static uint32_t old_count = 1;
		auto new_count = state.world.nation_size();
		if(new_count > old_count) {
			current_budget = state.world.nation_make_vectorizable_float_buffer();
			expected_total_price = state.world.nation_make_vectorizable_float_buffer();
			old_count = new_count;
		}
	}
	// Nobody should be using this dcon buffer at this time, so we can re-use it
	auto demand_buffer_set = [&](auto nation, dcon::unit_supply_and_build_commodity_id com_id, auto val) {
		state.world.nation_set_unit_supply_and_build_commodity_float_buffer_1(nation, com_id, val);
	};
	auto demand_buffer_get = [&](auto nation, dcon::unit_supply_and_build_commodity_id com_id) {
		return state.world.nation_get_unit_supply_and_build_commodity_float_buffer_1(nation, com_id);
	};
	// Set nation budget values and reset buffer
	state.world.execute_serial_over_nation([&](auto ids) {
		auto base_budget = state.world.nation_get_last_base_budget(ids);
		auto army_priority = ve::to_float(state.world.nation_get_land_spending(ids)) / 100.f;
		current_budget.set(ids, ve::max(0.f, base_budget * army_priority));
		expected_total_price.set(ids, 0.0f);
		state.world.for_each_unit_supply_and_build_commodity([&](dcon::unit_supply_and_build_commodity_id com_id) {
			demand_buffer_set(ids, com_id, ve::fp_vector{ 0.0f });
		});
	});
	// Add up total commodity demand from regiments per nation. We always want to populate demand as if we are trying to buy as many goods as it would take to fully supply all units, clamped by the budget allocated
	state.world.for_each_regiment([&](dcon::regiment_id regiment) {
		auto army = state.world.regiment_get_army_from_army_membership(regiment);
		auto nation = state.world.army_get_controller_from_army_control(army);
		if(nation) {
			auto accumulate_consumption = [&](dcon::commodity_id com_id, float amount) {
				auto union_com_id = state.world.commodity_get_unit_supply_and_build_commodity(com_id);
				demand_buffer_set(nation, union_com_id, demand_buffer_get(nation, union_com_id) + amount);
			};
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::supply>(state, nation, regiment, accumulate_consumption);
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::reinforcement>(state, nation, regiment, accumulate_consumption);
		}
	});
	// Calculate the total expected price per nation, when taking into account demand weights in their controlled states.
	// We need to calculate this to be a modifier on demand later
	state.world.execute_serial_over_market([&](auto markets) {
		auto states = state.world.market_get_zone_from_local_market(markets);
		auto controllers = state.world.state_instance_get_nation_from_state_control(states);
		auto nations_valid = ve::apply([&](dcon::nation_id nation) {
			return state.world.nation_is_valid(nation);
		}, controllers);

		state.world.for_each_unit_supply_and_build_commodity([&](dcon::unit_supply_and_build_commodity_id com_id) {
			auto nations_demand = demand_buffer_get(controllers, com_id);
			auto base_com_id = economy::unit_commodity_get_base_commodity(state, com_id);
			auto expected_stockpile_price = get_estimated_state_stockpile_purchase_price<price_estimation::theoretical_max>(state, markets, base_com_id, nations_demand);
			ve::apply([&](float expected_price, dcon::nation_id nation, bool valid) {
				if (valid) {
					expected_total_price.set(nation, expected_total_price.get(nation) + expected_price);
				}
			}, expected_stockpile_price, controllers, nations_valid);
		});
	});
	// Calculate the actual amount of demand to apply on each market, depending on the nation budget and how much we are expected to be able to afford
	state.world.execute_serial_over_market([&](auto markets) {
		auto states = state.world.market_get_zone_from_local_market(markets);
		auto controllers = state.world.state_instance_get_nation_from_state_control(states);
		auto controllers_valid = ve::apply([&](dcon::nation_id nation) {
			return state.world.nation_is_valid(nation);
		}, controllers);
		auto total_expected_price = expected_total_price.get(controllers);
		auto nation_budget = current_budget.get(controllers);
		auto can_afford_mult = ve::select(total_expected_price == 0, max_army_required_spend, ve::min(nation_budget / total_expected_price, max_army_required_spend));
		state.world.for_each_unit_supply_and_build_commodity([&](dcon::unit_supply_and_build_commodity_id com_id) {
			dcon::commodity_id base_commodity = economy::unit_commodity_get_base_commodity(state, com_id);
			auto percentage_weight = state.world.market_get_government_stockpile_demand_weights(markets, base_commodity);
			auto total_demand = demand_buffer_get(controllers, com_id);
			auto can_purchase = total_demand * percentage_weight * can_afford_mult;
			state.world.market_set_army_demand(markets, base_commodity, ve::select(controllers_valid, can_purchase, 0.0f));
		});
	});
}

void populate_navy_consumption(sys::state& state) {

	static auto current_budget = ve::vectorizable_buffer<float, dcon::nation_id>(uint32_t(1));
	static auto expected_total_price = ve::vectorizable_buffer<float, dcon::nation_id>(uint32_t(1));
	{
		static uint32_t old_count = 1;
		auto new_count = state.world.nation_size();
		if (new_count > old_count) {
			current_budget = state.world.nation_make_vectorizable_float_buffer();
			expected_total_price = state.world.nation_make_vectorizable_float_buffer();
			old_count = new_count;
		}
	}
	// Nobody should be using this dcon buffer at this time, so we can re-use it. Buffer 1 is already used in parallel by populating army demand...
	auto demand_buffer_set = [&](auto nation, dcon::unit_supply_and_build_commodity_id com_id, auto val) {
		state.world.nation_set_unit_supply_and_build_commodity_float_buffer_2(nation, com_id, val);
	};
	auto demand_buffer_get = [&](auto nation, dcon::unit_supply_and_build_commodity_id com_id) {
		return state.world.nation_get_unit_supply_and_build_commodity_float_buffer_2(nation, com_id);
	};
	// Set nation budget values and reset buffer
	state.world.execute_serial_over_nation([&](auto ids) {
		auto base_budget = state.world.nation_get_last_base_budget(ids);
		auto army_priority = ve::to_float(state.world.nation_get_naval_spending(ids)) / 100.f;
		current_budget.set(ids, ve::max(0.f, base_budget * army_priority));
		expected_total_price.set(ids, 0.0f);
		state.world.for_each_unit_supply_and_build_commodity([&](dcon::unit_supply_and_build_commodity_id com_id) {
			demand_buffer_set(ids, com_id, ve::fp_vector{ 0.0f });
		});
	});
	// Add up total commodity demand from ships per nation. We always want to populate demand as if we are trying to buy as many goods as it would take to fully supply all units, clamped by the budget allocated
	state.world.for_each_ship([&](dcon::ship_id ship) {
		auto navy = state.world.ship_get_navy_from_navy_membership(ship);
		auto nation = state.world.navy_get_controller_from_navy_control(navy);
		if(nation) {
			auto accumulate_consumption = [&](dcon::commodity_id com_id, float amount) {
				auto union_com_id = state.world.commodity_get_unit_supply_and_build_commodity(com_id);
				demand_buffer_set(nation, union_com_id, demand_buffer_get(nation, union_com_id) + amount);
			};
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::supply>(state, nation, ship, accumulate_consumption);
			military::accumulate_subunit_daily_goods_requirements<military::unit_consumption_type::reinforcement>(state, nation, ship, accumulate_consumption);
		}
	});
	// Calculate the total expected price per nation, when taking into account demand weights in their controlled states.
	// We need to calculate this to be a modifier on demand later
	state.world.execute_serial_over_market([&](auto markets) {
		auto states = state.world.market_get_zone_from_local_market(markets);
		auto controllers = state.world.state_instance_get_nation_from_state_control(states);
		auto nations_valid = ve::apply([&](dcon::nation_id nation) {
			return state.world.nation_is_valid(nation);
		}, controllers);
		state.world.for_each_unit_supply_and_build_commodity([&](dcon::unit_supply_and_build_commodity_id com_id) {
			auto nations_demand = demand_buffer_get(controllers, com_id);
			auto base_com_id = economy::unit_commodity_get_base_commodity(state, com_id);
			auto expected_stockpile_price = get_estimated_state_stockpile_purchase_price<price_estimation::theoretical_max>(state, markets, base_com_id, nations_demand);
			ve::apply([&](float expected_price, dcon::nation_id nation, bool valid) {
				if (valid) {
					expected_total_price.set(nation, expected_total_price.get(nation) + expected_price);
				}
			}, expected_stockpile_price, controllers, nations_valid);
		});
	});
	// Calculate the actual amount of demand to apply on each market, depending on the nation budget and how much we are expected to be able to afford
	state.world.execute_serial_over_market([&](auto markets) {
		auto states = state.world.market_get_zone_from_local_market(markets);
		auto controllers = state.world.state_instance_get_nation_from_state_control(states);
		auto controllers_valid = ve::apply([&](dcon::nation_id nation) {
			return state.world.nation_is_valid(nation);
		}, controllers);
		auto total_expected_price = expected_total_price.get(controllers);
		auto nation_budget = current_budget.get(controllers);
		auto can_afford_mult = ve::select(total_expected_price == 0, max_navy_required_spend, ve::min(nation_budget / total_expected_price, max_navy_required_spend));
		state.world.for_each_unit_supply_and_build_commodity([&](dcon::unit_supply_and_build_commodity_id com_id) {
			dcon::commodity_id base_commodity = economy::unit_commodity_get_base_commodity(state, com_id);
			auto percentage_weight = state.world.market_get_government_stockpile_demand_weights(markets, base_commodity);
			auto total_demand = demand_buffer_get(controllers, com_id);
			auto can_purchase = total_demand * percentage_weight * can_afford_mult;
			state.world.market_set_navy_demand(markets, base_commodity, ve::select(controllers_valid, can_purchase, 0.0f));
		});
	});
}

void add_total_govt_stockpile(sys::state& state, dcon::nation_id controller, dcon::commodity_id commodity, float amount) {
	float current_national = state.world.nation_get_total_stockpiles(controller, commodity);
	state.world.nation_set_total_stockpiles(controller, commodity, current_national + amount);
}
void subtract_total_govt_stockpile(sys::state& state, dcon::nation_id controller, dcon::commodity_id commodity, float amount) {
	float current_national = state.world.nation_get_total_stockpiles(controller, commodity);
	float to_sub = std::min(current_national, amount);
	state.world.nation_set_total_stockpiles(controller, commodity, current_national - to_sub);
}

void add_government_stockpile(sys::state& state, dcon::nation_id controller, dcon::market_id market, dcon::commodity_id commodity, float amount) {
	assert(amount >= 0.0f);
	assert(controller);
	float current_local = state.world.market_get_government_stockpile(market, commodity);
	state.world.market_set_government_stockpile(market, commodity, current_local + amount);
	add_total_govt_stockpile(state, controller, commodity, amount);
	assert(state.world.market_get_government_stockpile(market, commodity) >= 0.0f);
	assert(state.world.nation_get_total_stockpiles(controller, commodity) >= 0.0f);
}
void subtract_government_stockpile(sys::state& state, dcon::nation_id controller, dcon::market_id market, dcon::commodity_id commodity, float amount) {
	assert(amount >= 0.0f);
	assert(controller);
	float current_local = state.world.market_get_government_stockpile(market, commodity);
	float to_sub = std::min(current_local, amount);
	state.world.market_set_government_stockpile(market, commodity, current_local - to_sub);
	subtract_total_govt_stockpile(state, controller, commodity, amount);
	assert(state.world.market_get_government_stockpile(market, commodity) >= 0.0f);
	assert(state.world.nation_get_total_stockpiles(controller, commodity) >= 0.0f);
}

void add_rebel_stockpile(sys::state& state, dcon::market_id market, dcon::commodity_id commodity, float amount) {
	assert(amount >= 0.0f);
	assert(market);
	float current_local = state.world.market_get_government_stockpile(market, commodity);
	state.world.market_set_government_stockpile(market, commodity, current_local + amount);
	assert(state.world.market_get_government_stockpile(market, commodity) >= 0.0f);
}
void subtract_rebel_stockpile(sys::state& state, dcon::market_id market, dcon::commodity_id commodity, float amount) {
	assert(amount >= 0.0f);
	assert(market);
	float current_local = state.world.market_get_government_stockpile(market, commodity);
	float to_sub = std::min(current_local, amount);
	state.world.market_set_government_stockpile(market, commodity, current_local - to_sub);
	assert(state.world.market_get_government_stockpile(market, commodity) >= 0.0f);
}



spending_cost full_spending_cost(sys::state& state, dcon::nation_id n, float base_budget) {
	spending_cost costs = {
		.administration = 0.f,
		.construction = 0.f,
		.other = 0.f,
		.total = 0.f,
		.army = 0.f,
		.navy = 0.f,
		.stockpile = 0.f,
	};

	float total = 0.0f;


	auto const admin_spending = full_spendings_administration_before_refund(state, n, base_budget);
	costs.administration = admin_spending;
	total += admin_spending;

	assert(std::isfinite(total) && total >= 0.0f);

	float military_total = 0.f;
	uint32_t total_commodities = state.world.commodity_size();

	float construction_budget =
		std::max(
			0.f,
			float(state.world.nation_get_construction_spending(n))
			/ 100.0f
			* base_budget
		);
	float land_budget = std::max(
			0.f,
			float(state.world.nation_get_land_spending(n))
			/ 100.0f
			* base_budget
	);
	float navy_budget = std::max(
			0.f,
			float(state.world.nation_get_naval_spending(n))
			/ 100.0f
			* base_budget
	);
	float stockpile_budget = std::max(
			0.f,
			float(state.world.nation_get_stockpile_spending(n))
			/ 100.0f
			* base_budget
	);

	float o_spending = float(state.world.nation_get_overseas_spending(n)) / 100.f;

	float total_construction_costs = 0.f;
	float total_navy_costs = 0.0f;
	float total_army_costs = 0.0f;
	float total_stockpiling_costs = 0.0f;
	// Govt stockpile demand is done in controlled states
	state.world.nation_for_each_state_control(n, [&](auto soid) {
		auto local_state = state.world.state_control_get_state(soid);
		auto local_market = state.world.state_instance_get_market_from_local_market(local_state);
		for(uint32_t i = 1; i < total_commodities; ++i) {
			dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };
			total_army_costs += state.world.market_get_army_demand(local_market, cid) * state.world.market_get_price(local_market, cid);
			total_navy_costs += state.world.market_get_navy_demand(local_market, cid) * state.world.market_get_price(local_market, cid);
			total_construction_costs += state.world.market_get_government_construction_demand(local_market, cid) * state.world.market_get_price(local_market, cid);
			total_stockpiling_costs += state.world.market_get_government_stockpile_demand(local_market, cid) * state.world.market_get_price(local_market, cid);
		}
	});
	//costs.construction = std::min(construction_budget, total_construction_costs);
	//total += (std::min(land_budget, total_army_costs) + std::min(navy_budget, total_navy_costs) + costs.construction + std::min(stockpile_budget, total_stockpiling_costs));
	costs.construction = total_construction_costs;
	costs.army = total_army_costs;
	costs.navy = total_navy_costs;
	costs.stockpile = total_stockpiling_costs;
	total += (total_army_costs + total_navy_costs + costs.construction + total_stockpiling_costs);

	auto capital_state = state.world.province_get_state_membership(state.world.nation_get_capital(n));
	auto capital_market = state.world.state_instance_get_market_from_local_market(capital_state);

	assert(std::isfinite(total) && total >= 0.0f);
	// ONLY attempt to consume the goods if we control the capital state. If we do not, then we get the maximum overseas penality. This isn't ideal, but the best solution until it can be reworked
	if(state.world.state_instance_get_nation_from_state_control(capital_state) == n) {
		auto overseas_factor = state.defines.province_overseas_penalty * float(state.world.nation_get_owned_province_count(n) - state.world.nation_get_central_province_count(n));
		if(overseas_factor > 0) {
			for(uint32_t i = 1; i < total_commodities; ++i) {
				dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };
				if(state.world.commodity_get_overseas_penalty(cid) && (state.world.commodity_get_is_available_from_start(cid) || state.world.nation_get_unlocked_commodities(n, cid))) {
					total += overseas_factor * state.world.market_get_price(capital_market, cid) * o_spending;
				}
			}
		}
	}

	assert(std::isfinite(total) && total >= 0.0f);

	// direct payments to pops
	auto capitalists_key = demographics::to_key(state, state.culture_definitions.capitalists);
	auto aristocracy_key = demographics::to_key(state, state.culture_definitions.aristocrat);
	auto capitalists = state.world.nation_get_demographics(n, capitalists_key);
	auto aristocrats = state.world.nation_get_demographics(n, aristocracy_key);

	if(capitalists + aristocrats > 0) {
		total += base_budget * float(state.world.nation_get_domestic_investment_spending(n)) / 100.f;
	}

	auto const m_spending = float(state.world.nation_get_military_spending(n)) / 100.f;

	auto const p_level = std::max(0.f, state.world.nation_get_modifier_values(n, sys::national_mod_offsets::pension_level));
	auto const unemp_level = std::max(0.f, state.world.nation_get_modifier_values(n, sys::national_mod_offsets::unemployment_benefit));

	if(p_level + unemp_level > 0.f) {
		total += base_budget * float(state.world.nation_get_social_spending(n)) / 100.0f;
	}

	total += economy::national_budget::estimate_education_spending_before_refund(state, n);

	state.world.nation_for_each_state_ownership(n, [&](auto soid) {
		auto local_state = state.world.state_ownership_get_state(soid);
		auto market = state.world.state_instance_get_market_from_local_market(local_state);

		state.world.for_each_pop_type([&](dcon::pop_type_id pt) {
			auto key = demographics::to_key(state, pt);
			auto adj_pop_of_type =
				state.world.state_instance_get_demographics(local_state, key)
				/ state.defines.alice_needs_scaling_factor;

			if(adj_pop_of_type <= 0)
				return;

			auto ln_type = culture::income_type(state.world.pop_type_get_life_needs_income_type(pt));
			if(ln_type == culture::income_type::military) {
				total += m_spending * adj_pop_of_type * state.world.market_get_life_needs_costs(market, pt) * payouts_spending_multiplier;
			}

			auto en_type = culture::income_type(state.world.pop_type_get_everyday_needs_income_type(pt));
			if(en_type == culture::income_type::military) {
				total += m_spending * adj_pop_of_type * state.world.market_get_everyday_needs_costs(market, pt) * payouts_spending_multiplier;
			}

			auto lx_type = culture::income_type(state.world.pop_type_get_luxury_needs_income_type(pt));
			if(lx_type == culture::income_type::military) {
				total += m_spending * adj_pop_of_type * state.world.market_get_luxury_needs_costs(market, pt) * payouts_spending_multiplier;
			}

			assert(std::isfinite(total) && total >= 0.0f);
		});
	});

	total += state.world.nation_get_subsidy_token_total(n) == 0.f ? 0.f : base_budget * float(state.world.nation_get_subsidies_spending(n)) / 100.f;

	assert(std::isfinite(total) && total >= 0.0f);

	costs.total = total;
	costs.other = total - costs.construction - costs.administration;

	return costs;
}


float estimate_overseas_penalty_spending_before_refund(sys::state& state, dcon::nation_id n) {
	float total = 0.0f;
	auto capital = state.world.nation_get_capital(n);
	auto capital_state = state.world.province_get_state_membership(capital);
	auto market = state.world.state_instance_get_market_from_local_market(capital_state);
	// ONLY attempt to consume the goods if we control the capital state. If we do not, then we get the maximum overseas penality. This isn't ideal, but the best solution until it can be reworked
	if(state.world.state_instance_get_nation_from_state_control(capital_state) == n) {
		auto overseas_factor = state.defines.province_overseas_penalty * float(state.world.nation_get_owned_province_count(n) - state.world.nation_get_central_province_count(n));
		uint32_t total_commodities = state.world.commodity_size();
		if(overseas_factor > 0) {
			for(uint32_t i = 1; i < total_commodities; ++i) {
				dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };

				if(state.world.commodity_get_overseas_penalty(cid) && (state.world.commodity_get_is_available_from_start(cid) || state.world.nation_get_unlocked_commodities(n, cid))) {
					total +=
						overseas_factor
						* state.world.market_get_price(market, cid);
				}
			}
		}
	}
	return total;
}
float estimate_overseas_penalty_spending_after_refund(sys::state& state, dcon::nation_id n) {
	float total = 0.0f;
	auto capital = state.world.nation_get_capital(n);
	auto capital_state = state.world.province_get_state_membership(capital);
	auto market = state.world.state_instance_get_market_from_local_market(capital_state);
	// ONLY attempt to consume the goods if we control the capital state. If we do not, then we get the maximum overseas penality. This isn't ideal, but the best solution until it can be reworked
	if(state.world.state_instance_get_nation_from_state_control(capital_state) == n) {
		auto overseas_factor = state.defines.province_overseas_penalty * float(state.world.nation_get_owned_province_count(n) - state.world.nation_get_central_province_count(n));
		uint32_t total_commodities = state.world.commodity_size();
		if(overseas_factor > 0) {
			for(uint32_t i = 1; i < total_commodities; ++i) {
				dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };

				if(state.world.commodity_get_overseas_penalty(cid) && (state.world.commodity_get_is_available_from_start(cid) || state.world.nation_get_unlocked_commodities(n, cid))) {
					total +=
						overseas_factor
						* state.world.market_get_price(market, cid)
						* state.world.market_get_actual_probability_to_buy(market, cid);
				}
			}
		}
	}
	return total;
}

float full_private_investment_cost(sys::state& state, dcon::nation_id n) {
	float total = 0.0f;
	state.world.nation_for_each_state_ownership(n, [&](auto soid) {
		auto local_state = state.world.state_ownership_get_state(soid);
		auto market = state.world.state_instance_get_market_from_local_market(local_state);
		uint32_t total_commodities = state.world.commodity_size();
		for(uint32_t i = 1; i < total_commodities; ++i) {
			dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };
			total +=
				state.world.market_get_private_construction_demand(market, cid)
				* state.world.market_get_price(market, cid);
		}
	});
	return total;
}

// LOCAL DIAGNOSTIC switch; defined early because the consumption probes use it.
static bool const nan_watch = []() {
	auto s = std::getenv("ALICE_NAN_WATCH");
	return s && std::atoi(s) != 0;
}();

void update_private_consumption(sys::state& state, dcon::nation_id n, float private_investment_scale) {
	uint32_t total_commodities = state.world.commodity_size();
	state.world.nation_for_each_state_ownership(n, [&](auto soid) {
		auto local_state = state.world.state_ownership_get_state(soid);
		auto market = state.world.state_instance_get_market_from_local_market(local_state);

		for(uint32_t i = 1; i < total_commodities; ++i) {
			dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };
			auto const amount = state.world.market_get_private_construction_demand(market, cid) * private_investment_scale;
			if(nan_watch && !std::isfinite(amount)) {
				fprintf(stderr, "NANWATCH private_consumption nation=%u market=%u commodity=%u base=%g scale=%g\n",
					n.index(), market.index(), cid.index(), state.world.market_get_private_construction_demand(market, cid), private_investment_scale);
				std::fflush(stderr);
				std::abort();
			}
			register_demand(state, market, cid, amount);
		}
	});
}






void update_national_consumption(sys::state& state, dcon::nation_id n, float spending_scale, float base_budget) {
	uint32_t total_commodities = state.world.commodity_size();
	float o_spending = float(state.world.nation_get_overseas_spending(n)) / 100.0f;

	state.world.nation_for_each_state_control(n, [&](auto soid) {
		auto local_state = state.world.state_control_get_state(soid);
		auto market = state.world.state_instance_get_market_from_local_market(local_state);

		for(uint32_t i = 1; i < total_commodities; ++i) {
			dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };
			auto actual_stockpile_demand = economy::combined_government_stockpile_demand(state, market, cid);
			trace_gov_register_demand(
				state, n, market, cid,
				state.world.market_get_army_demand(market, cid),
				state.world.market_get_navy_demand(market, cid),
				state.world.market_get_government_construction_demand(market, cid),
				state.world.market_get_government_stockpile_demand(market, cid),
				actual_stockpile_demand * spending_scale,
				state.world.market_get_price(market, cid),
				spending_scale
			);
			if(nan_watch && !std::isfinite(actual_stockpile_demand * spending_scale)) {
				fprintf(stderr, "NANWATCH national_consumption nation=%u market=%u commodity=%u stockpile_demand=%g spending_scale=%g base_budget=%g\n",
					n.index(), market.index(), cid.index(), actual_stockpile_demand, spending_scale, base_budget);
				std::fflush(stderr);
				std::abort();
			}
			register_demand(
			state,
			market,
			cid,
			actual_stockpile_demand * spending_scale
			);

		}
	});

	auto capital = state.world.nation_get_capital(n);
	auto capital_state = state.world.province_get_state_membership(capital);
	// ONLY attempt to consume the goods if we control the capital state. If we do not, then we get the maximum overseas penality. This isn't ideal, but the best solution until it can be reworked
	if(state.world.state_instance_get_nation_from_state_control(capital_state) == n) {
		auto market = state.world.state_instance_get_market_from_local_market(capital_state);

		auto overseas_factor = state.defines.province_overseas_penalty * float(state.world.nation_get_owned_province_count(n) - state.world.nation_get_central_province_count(n));
		if(overseas_factor > 0.f) {
			for(uint32_t i = 1; i < total_commodities; ++i) {
				dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };
				if(state.world.commodity_get_overseas_penalty(cid) && (state.world.commodity_get_is_available_from_start(cid) || state.world.nation_get_unlocked_commodities(n, cid))) {
					auto sat = state.world.market_get_expected_probability_to_buy(market, cid);
					auto sat_importance = std::min(1.f, 1.f / (state.world.market_get_price(market, cid) + 0.001f));
					auto sat_coefficient = (sat_importance + (1.f - sat_importance) * sat);

					auto const overseas_amount = overseas_factor * spending_scale * o_spending * sat_coefficient;
					if(nan_watch && !std::isfinite(overseas_amount)) {
						fprintf(stderr, "NANWATCH overseas_consumption nation=%u market=%u commodity=%u overseas_factor=%g spending_scale=%g o_spending=%g sat=%g\n",
							n.index(), market.index(), cid.index(), overseas_factor, spending_scale, o_spending, sat_coefficient);
						std::fflush(stderr);
						std::abort();
					}
					register_demand(state, market, cid, overseas_amount);
				}
			}
		}
	}
	
}

// ### Private Investment ###

const inline float courage = 1.0f;
const inline float days_prepaid = 200.f;

/* Returns number of initiated projects */
std::vector<full_construction_factory> estimate_private_investment_upgrade(sys::state& state, dcon::nation_id nid, float est_private_const_spending) {
	std::vector<full_construction_factory> res;
	auto n = dcon::fatten(state.world, nid);
	auto nation_rules = n.get_combined_issue_rules();

	if(!n.get_is_civilized()) {
		return res;
	}
	if((nation_rules & issue_rule::pop_expand_factory) == 0) {
		return res;
	}

	// check if current projects are already too expensive for capitalists to manage
	float total_cost = est_private_const_spending * days_prepaid * 40.f;
	float total_cost_added = 0.f;
	float current_inv = n.get_private_investment() * investment_pool_investment_per_day;

	if(current_inv * courage < total_cost + total_cost_added) {
		return res;
	}
	if(current_inv <= total_cost) {
		return res;
	}

	static std::vector<dcon::factory_type_id> desired_types;
	desired_types.clear();

	static std::vector<dcon::province_id> provinces_in_order;
	provinces_in_order.clear();
	for(auto si : n.get_province_ownership()) {
		if(si.get_province().get_state_membership().get_capital().get_is_colonial() == false) {
			provinces_in_order.push_back(si.get_province().id);
		}
	}

	std::sort(
		provinces_in_order.begin(),
		provinces_in_order.end(),
		[&](dcon::province_id a, dcon::province_id b
			) {
				auto a_pop = state.world.province_get_demographics(a, demographics::total);
				auto b_pop = state.world.province_get_demographics(b, demographics::total);
				if(a_pop != b_pop)
					return a_pop > b_pop;
				return a.index() < b.index(); // force total ordering
	});

	//upgrade all good targets!!!
	//upgrading only one per run is too slow and leads to massive unemployment!!!

	for(auto s : provinces_in_order) {
		auto sid = state.world.province_get_state_membership(s);
		auto market = state.world.state_instance_get_market_from_local_market(sid);

		float profit = 0.0f;
		dcon::factory_id selected_factory;

		// is there an upgrade target ?
		for(auto f : state.world.province_get_factory_location(s)) {
			if(
				factory_total_employment_score(state, f.get_factory()) >= 0.9f) {
				auto type = f.get_factory().get_building_type();
				auto ug_in_progress = false;
				for(auto c : state.world.province_get_factory_construction(s)) {
					if(c.get_type() == type) {
						ug_in_progress = true;
						break;
					}
				}

				if(ug_in_progress) {
					continue;
				}

				if(auto new_p = explain_last_factory_profit(state, f.get_factory()).profit / (f.get_factory().get_size() + 1);
					new_p > profit
				) {
					profit = new_p;
					selected_factory = f.get_factory();
				}
			}
		}
		if(selected_factory && profit > 0.f) {
			auto ft = state.world.factory_get_building_type(selected_factory);
			auto time = factory_building_construction_time(state, ft, true);
			auto cm = factory_build_cost_multiplier(state, nid, state.world.factory_get_province_from_factory_location(selected_factory), true);
			auto& costs = state.world.factory_type_get_construction_costs(ft);

			float added_cost = 0.0f;
			for(uint32_t i = 0; i < commodity_set::set_size; ++i) {
				if(costs.commodity_type[i]) {
					added_cost +=
						costs.commodity_amounts[i]
						* state.world.market_get_price(market, costs.commodity_type[i])
						* cm
						/ float(time) ;
				} else {
					break;
				}
			}
			total_cost_added += added_cost * days_prepaid;

			if(current_inv * courage < total_cost + total_cost_added) {
				break;
			}
			res.push_back({ added_cost, n, s, true, true, state.world.factory_get_building_type(selected_factory) });
		}
	}

	return res;
}

/* Returns number of initiated projects */
// LOCAL EXPERIMENT (ALICE_EXP_PROFIT_CONSTRUCTION=1): when selecting a new factory type, choose
// the candidate with the shortest payback = construction cost / profit, instead of a random
// candidate from the desired list. Default 0 keeps upstream behaviour.
static bool const profit_construction = []() {
	auto s = std::getenv("ALICE_EXP_PROFIT_CONSTRUCTION");
	return s && std::atoi(s) != 0;
}();

std::vector<full_construction_factory> estimate_private_investment_construct(sys::state& state, dcon::nation_id nid, bool craved, float est_private_const_spending, bool& potential_target_exists) {
	std::vector<full_construction_factory> res;

	auto n = dcon::fatten(state.world, nid);
	auto nation_rules = n.get_combined_issue_rules();

	if(!n.get_is_civilized()) {
		return res;
	}
	if((nation_rules & issue_rule::pop_build_factory) == 0) {
		return res;
	}

	// check if current projects are already too expensive for capitalists to manage
	float total_cost = est_private_const_spending * days_prepaid;
	float total_cost_added = 0.f;
	float current_inv = n.get_private_investment() * investment_pool_investment_per_day;

	if(current_inv * courage < total_cost + total_cost_added) {
		return res;
	}

	std::vector<dcon::factory_type_id> desired_types;
	desired_types.clear();

	std::vector<dcon::province_id> provinces_in_order;
	provinces_in_order.clear();
	for(auto si : n.get_province_ownership()) {
		if(si.get_province().get_state_membership().get_capital().get_is_colonial() == false) {
			provinces_in_order.push_back(si.get_province().id);
		}
	}

	std::sort(
		provinces_in_order.begin(),
		provinces_in_order.end(),
		[&](dcon::province_id a, dcon::province_id b
			) {
				auto a_pop = state.world.province_get_demographics(a, demographics::total);
				auto b_pop = state.world.province_get_demographics(b, demographics::total);
				if(a_pop != b_pop)
					return a_pop > b_pop;
				return a.index() < b.index(); // force total ordering
	});

	for(auto s : provinces_in_order) {
		auto existing_constructions = state.world.province_get_factory_construction(s);
		if(existing_constructions.begin() != existing_constructions.end())
			continue; // already building

		int32_t num_factories = province_factory_count(state, s);
		auto urbanisation = state.world.province_get_advanced_province_building_max_private_size(s, advanced_province_buildings::list::local_cities_and_towns);

		if(num_factories >= int32_t(state.defines.factories_per_state * urbanisation / economy::factories_per_state_required_city_size)) {
			continue;
		}

		auto sid = state.world.province_get_state_membership(s);
		auto market = state.world.state_instance_get_market_from_local_market(sid);

		// randomly try a valid (check coastal, unlocked, non existing) factory
		desired_types.clear();
		if(craved) {
			ai::get_craved_factory_types(state, n, market, s, desired_types, true);
		} else {
			ai::get_desired_factory_types(state, n, market, s, desired_types, true);
		}

		if(desired_types.empty()) {
			continue;
		}

		auto selected = desired_types[
			rng::reduce(uint32_t(rng::get_random(state, uint32_t((n.id.index() << 6) ^ s.index()))), uint32_t(desired_types.size()))
		];
		if(profit_construction) {
			auto const wage = state.world.province_get_labor_price(s, economy::labor::basic_education) * 2.f;
			float best_payback = std::numeric_limits<float>::infinity();
			dcon::factory_type_id best{};
			for(auto t : desired_types) {
				if(state.world.factory_type_get_is_coastal(t) && !state.world.province_get_port_to(s))
					continue;
				auto const cost = economy::factory_type_build_cost(state, nid, s, t, true) + 0.1f;
				auto const output = economy::factory_type_output_cost(state, nid, market, t);
				auto const input = economy::factory_type_input_cost(state, nid, market, t) + 0.1f;
				auto const profit = output - input - wage * float(state.world.factory_type_get_base_workforce(t));
				if(!(profit > 0.f))
					continue;
				auto const payback = cost / std::max(0.00001f, profit);
				if(payback < best_payback) {
					best_payback = payback;
					best = t;
				}
			}
			if(best)
				selected = best;
		}

		if(
			state.world.factory_type_get_is_coastal(selected)
			&& !state.world.province_get_port_to(s)
		)
			continue;

		bool already_in_progress = [&]() {
			for(auto p : state.world.province_get_factory_construction(s)) {
				if(p.get_type() == selected)
					return true;
			}
			return false;
			}();

		if(already_in_progress)
			continue;


		bool present_in_location = false;
		for(auto fac : state.world.province_get_factory_location(s)) {
			auto type = fac.get_factory().get_building_type();
			if(selected == type) {
				present_in_location = true;
				break;
			}
		}

		if(present_in_location) {
			continue;
		}

		potential_target_exists = true;

		auto& costs = state.world.factory_type_get_construction_costs(selected);
		auto time = factory_building_construction_time(state, selected, false);

		float added_cost = 0.0f;
		for(uint32_t i = 0; i < commodity_set::set_size; ++i) {
			if(costs.commodity_type[i]) {
				added_cost +=
					costs.commodity_amounts[i]
					* state.world.market_get_price(market, costs.commodity_type[i])
					/ float(time);
			} else {
				break;
			}
		}
		if((total_cost + total_cost_added > 0.f) && (current_inv * courage < total_cost + total_cost_added + added_cost * days_prepaid)) {
			break;
		}
		total_cost_added += added_cost * days_prepaid;
		res.push_back(economy::full_construction_factory{ added_cost, n, s, true, false, selected });
	}

	return res;
}

std::vector<full_construction_province> estimate_private_investment_province(sys::state& state, dcon::nation_id nid, float est_private_const_spending) {
	auto n = dcon::fatten(state.world, nid);
	auto nation_rules = n.get_combined_issue_rules();

	// check if current projects are already too expensive for capitalists to manage
	float total_cost = est_private_const_spending * days_prepaid * 40.f;
	float total_cost_added = 0.f;
	float current_inv = n.get_private_investment() * investment_pool_investment_per_day;

	std::vector<full_construction_province> res;

	if(current_inv <= total_cost) {
		return res;
	}

	if(!n.get_is_civilized()) {
		return res;
	}

	if((nation_rules & issue_rule::pop_build_factory) == 0) {
		return res;
	}

	static std::vector<std::pair<dcon::province_id, float>> provinces_in_order;
	provinces_in_order.clear();
	for(auto si : n.get_state_ownership()) {
		if(si.get_state().get_capital().get_is_colonial() == false) {
			auto s = si.get_state().id;
			auto d = state.world.state_instance_get_definition(s);
			float num_factories = 0;
			for(auto p : state.world.state_definition_get_abstract_state_membership(d)) {
				if(province::generic_can_build_railroads(state, p.get_province(), n) &&
						p.get_province().get_nation_from_province_ownership() == n) {
					for(auto f : p.get_province().get_factory_location())
						num_factories += get_factory_level(state, f.get_factory());
					provinces_in_order.emplace_back(p.get_province().id, num_factories);
				}
			}
			// The state's number of factories is intentionally given
			// to all the provinces within the state so the
			// railroads aren't just built on a single province within a state
			for(auto p : state.world.state_definition_get_abstract_state_membership(d)) {
				if(province::generic_can_build_railroads(state, p.get_province(), n) &&
						p.get_province().get_nation_from_province_ownership() == n)
					provinces_in_order.emplace_back(p.get_province().id, num_factories);
			}
		}
	}
	if(!provinces_in_order.empty()) {
		std::pair<dcon::province_id, float> best_p = provinces_in_order[0];
		for(auto e : provinces_in_order)
			if(e.second > best_p.second)
				best_p = e;

		auto sid = state.world.province_get_state_membership(best_p.first);
		auto market = state.world.state_instance_get_market_from_local_market(sid);

		auto costs = state.economy_definitions.building_definitions[int32_t(province_building_type::railroad)].cost;
		auto time = state.economy_definitions.building_definitions[int32_t(province_building_type::railroad)].time;
		float added_cost = 0.0f;

		for(uint32_t i = 0; i < commodity_set::set_size; ++i) {
			if(costs.commodity_type[i]) {
				added_cost +=
					costs.commodity_amounts[i]
					* state.world.market_get_price(market, costs.commodity_type[i])
					/ float(time);
			} else {
				break;
			}
		}

		total_cost_added += added_cost * days_prepaid;
		if(n.get_private_investment() * investment_pool_investment_per_day * courage < total_cost + total_cost_added) {
			return res;
		}

		res.push_back({ added_cost, n, best_p.first , true, province_building_type::railroad });
	}

	return res;
}

void run_private_investment(sys::state& state) {
	// make new investments
	for(auto n : state.world.in_nation) {
		auto nation_rules = n.get_combined_issue_rules();

		//we do not want to delete unciv money
		if(n.get_is_civilized()) {
			if(n.get_owned_province_count() > 0 && ((nation_rules & issue_rule::pop_build_factory) != 0 || (nation_rules & issue_rule::pop_expand_factory) != 0)) {
				float est_private_const_spending = estimate_private_construction_spendings(state, n);
				bool stop = false;
				auto craved_constructions = estimate_private_investment_construct(state, n, true, est_private_const_spending, stop);
				for(auto const& r : craved_constructions) {
					if(economy::do_resource_potentials_allow_construction(state, r.nation, r.province, r.type)) {
						auto new_up = fatten(
						state.world,
						state.world.force_create_factory_construction(r.province, r.nation)
						);

						new_up.set_is_pop_project(r.is_pop_project);
						new_up.set_is_upgrade(r.is_upgrade);
						new_up.set_type(r.type);
						const auto& base_cost = state.world.factory_type_get_construction_costs(r.type);

						est_private_const_spending += r.cost;
					}
				}

				if(stop) {
					continue;
				}

				/*
				auto upgrades = estimate_private_investment_upgrade(state, n, est_private_const_spending);

				for(auto const& r : upgrades) {
					auto new_up = fatten(
					state.world,
					state.world.force_create_factory_construction(r.province, r.nation)
					);

					new_up.set_is_pop_project(r.is_pop_project);
					new_up.set_is_upgrade(r.is_upgrade);
					new_up.set_type(r.type);
					est_private_const_spending += r.cost;
				}
				*/

				auto constructions = estimate_private_investment_construct(state, n, false, est_private_const_spending, stop);

				for(auto const& r : constructions) {
					if(economy::do_resource_potentials_allow_construction(state, r.nation, r.province, r.type)) {
						auto new_up = fatten(
						state.world,
						state.world.force_create_factory_construction(r.province, r.nation)
						);

						new_up.set_is_pop_project(r.is_pop_project);
						new_up.set_is_upgrade(r.is_upgrade);
						new_up.set_type(r.type);
						const auto& base_cost = state.world.factory_type_get_construction_costs(r.type);
						est_private_const_spending += r.cost;
					}
				}

				if(stop) {
					continue;
				}

				auto province_constr = estimate_private_investment_province(state, n, est_private_const_spending);

				for(auto const& r : province_constr) {
					auto new_rr = fatten(
						state.world,
						state.world.force_create_province_building_construction(r.province, r.nation)
					);
					const auto& base_cost = state.economy_definitions.building_definitions[uint8_t(r.type)].cost;
					new_rr.set_is_pop_project(r.is_pop_project);
					new_rr.set_type(uint8_t(r.type));
					est_private_const_spending += r.cost;
				}

				// If nowhere to invest
				if(est_private_const_spending < 1.f && craved_constructions.size() == 0 && constructions.size() == 0 && province_constr.size() == 0) {
					// If it's an overlord - prioritize distributing some private invesmtent to subjects
					// If it's a subject - transfer private investment to overlord
					auto rel = state.world.nation_get_overlord_as_subject(n);
					auto overlord = state.world.overlord_get_ruler(rel);

					auto amt = state.world.nation_get_private_investment(n) * state.defines.alice_privateinvestment_subject_transfer / 100.f;
					state.world.nation_set_private_investment(n, state.world.nation_get_private_investment(n) - amt);

					auto subjects = nations::nation_get_subjects(state, n);
					if(subjects.size() > 0) {
						auto part = amt / subjects.size();
						for(auto s : subjects) {
							state.world.nation_set_private_investment(s, state.world.nation_get_private_investment(s) + part);
						}
					} else if(overlord) {
						state.world.nation_set_private_investment(overlord, state.world.nation_get_private_investment(overlord) + amt);
					}
				}
			} else { // private investment not allowed
				state.world.nation_set_private_investment(n, 0.0f);
			}
		}
	}


}


// AWESOME ECONOMY PROFILE TOOLS
 //static auto pf = fopen("performance_record", "w");
// static inline int64_t GetTicks() {
// 	LARGE_INTEGER ticks;
// 	if(!QueryPerformanceCounter(&ticks)) {
// 		std::abort();
// 	}
// 	return ticks.QuadPart;
// }

/*
static auto pf = fopen("money_record", "w");
static int columns = 0;
static int column = 0;
static bool no_more_columns = false;
static float total_history;
static ankerl::unordered_dense::map<std::string, float> total_history_per_label;
static ankerl::unordered_dense::map<std::string, nation_monetary_breakdown> total_history_full_per_label;
static float previous_total;
*/
/*
Funnily enough, this place is great to put logging into because of the passed name.
*/
// LOCAL DIAGNOSTIC (ALICE_NAN_WATCH=1): scan primary economic state after each stage and abort at
// the first non-finite value, reporting date/stage/entity. Read-only; no economic effect.
static void nan_watch_scan(sys::state& state, char const* tag) {
	if(!nan_watch)
		return;
	auto const ymd = state.current_date.to_ymd(state.start_date);
	char d[32];
	std::snprintf(d, sizeof(d), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	auto fail = [&](char const* what, uint32_t mi, uint32_t ci, float v) {
		fprintf(stderr, "NANWATCH %s %s %s market=%u commodity=%u value=%g\n", d, tag, what, mi, ci, v);
		std::fflush(stderr);
		std::abort();
	};
	state.world.for_each_market([&](dcon::market_id m) {
		auto const money = state.world.market_get_stockpile(m, economy::money);
		if(!std::isfinite(money))
			fail("market_money", m.index(), 0u, money);
		for(uint32_t ki = 1; ki < state.world.commodity_size(); ++ki) {
			dcon::commodity_id c{ dcon::commodity_id::value_base_t(ki) };
			auto const pr = state.world.market_get_price(m, c);
			if(!std::isfinite(pr))
				fail("price", m.index(), ki, pr);
			auto const st = state.world.market_get_stockpile(m, c);
			if(!std::isfinite(st))
				fail("stockpile", m.index(), ki, st);
			auto const sp = state.world.market_get_supply(m, c);
			if(!std::isfinite(sp))
				fail("supply", m.index(), ki, sp);
			auto const ad = state.world.market_get_army_demand(m, c);
			if(!std::isfinite(ad))
				fail("army_demand", m.index(), ki, ad);
			auto const gd = state.world.market_get_government_construction_demand(m, c);
			if(!std::isfinite(gd))
				fail("gov_construction_demand", m.index(), ki, gd);
			auto const sd = state.world.market_get_government_stockpile_demand(m, c);
			if(!std::isfinite(sd))
				fail("gov_stockpile_demand", m.index(), ki, sd);
			auto const idm = state.world.market_get_intermediate_demand(m, c);
			if(!std::isfinite(idm))
				fail("intermediate_demand", m.index(), ki, idm);
			auto const dm = state.world.market_get_demand(m, c);
			if(!std::isfinite(dm))
				fail("demand", m.index(), ki, dm);
		}
	});
	state.world.for_each_province([&](dcon::province_id p) {
		auto const rb = state.world.province_get_rgo_bank(p);
		if(!std::isfinite(rb))
			fail("rgo_bank", p.index(), 0u, rb);
		auto const fb = state.world.province_get_factory_bank(p);
		if(!std::isfinite(fb))
			fail("factory_bank", p.index(), 0u, fb);
		auto const ab = state.world.province_get_artisan_bank(p);
		if(!std::isfinite(ab))
			fail("artisan_bank", p.index(), 0u, ab);
	});
	state.world.for_each_pop([&](dcon::pop_id p) {
		auto const sv = state.world.pop_get_savings(p);
		if(!std::isfinite(sv) || sv < -1e-3f)
			fail("pop_savings", p.index(), 0u, sv);
	});
	state.world.for_each_nation([&](dcon::nation_id n) {
		auto const tr = state.world.nation_get_treasury(n);
		if(!std::isfinite(tr))
			fail("treasury", n.index(), 0u, tr);
		auto const nb = state.world.nation_get_national_bank(n);
		if(!std::isfinite(nb))
			fail("national_bank", n.index(), 0u, nb);
		auto const sl = state.world.nation_get_spending_level(n);
		if(!std::isfinite(sl))
			fail("spending_level", n.index(), 0u, sl);
		auto const lb = state.world.nation_get_last_base_budget(n);
		if(!std::isfinite(lb))
			fail("last_base_budget", n.index(), 0u, lb);
		auto const tp = state.world.nation_get_subsidy_token_price(n);
		if(!std::isfinite(tp))
			fail("subsidy_token_price", n.index(), 0u, tp);
		auto const pi = state.world.nation_get_private_investment(n);
		if(!std::isfinite(pi))
			fail("private_investment", n.index(), 0u, pi);
	});
}

// LOCAL TRACE (ALICE_TRACE_MONEY_LEDGER=1): sum every money pool after each stage and report the
// stages that create or destroy money. Read-only; no economic effect.
static bool const money_ledger_trace = []() {
	auto s = std::getenv("ALICE_TRACE_MONEY_LEDGER");
	return s && std::atoi(s) != 0;
}();
static double money_pool_total(sys::state& state) {
	// LOCAL: match headless_run's net_money definition exactly: market money + pop savings +
	// treasury + national bank (the clean upstream has no trade-house debt pool).
	double total = 0.0;
	state.world.for_each_market([&](dcon::market_id m) {
		total += double(state.world.market_get_stockpile(m, economy::money));
	});
	state.world.for_each_pop([&](dcon::pop_id p) {
		total += double(state.world.pop_get_savings(p));
	});
	state.world.for_each_nation([&](dcon::nation_id n) {
		if(state.world.nation_get_owned_province_count(n) == 0)
			return;
		total += double(state.world.nation_get_treasury(n));
		total += double(state.world.nation_get_national_bank(n));
	});
	total += government_purchase_escrow_total();
	total += factory_input_escrow_total();
	total += trade_credit_lender_balance();
	return total;
}
// LOCAL TRACE (ALICE_TRACE_MONEY_LEDGER=1): wide pool definition used by the monthly MONEYAUDIT.
// It adds producer, rent, dividend and private-investment pools so transfers are not mistaken for
// money creation. Read-only; no economic effect.
static double money_pool_total_wide(sys::state& state) {
	double total = 0.0;
	state.world.for_each_market([&](dcon::market_id m) {
		total += double(state.world.market_get_stockpile(m, economy::money));
		total += double(state.world.market_get_pop_investments(m));
		total += double(state.world.market_get_pop_dividends(m));
	});
	state.world.for_each_pop([&](dcon::pop_id p) {
		total += double(state.world.pop_get_savings(p));
	});
	state.world.for_each_nation([&](dcon::nation_id n) {
		if(!state.world.nation_is_valid(n))
			return;
		total += double(state.world.nation_get_treasury(n));
		total += double(state.world.nation_get_national_bank(n));
		total += double(state.world.nation_get_private_investment(n));
	});
	state.world.for_each_province([&](dcon::province_id p) {
		total += double(state.world.province_get_rgo_bank(p));
		total += double(state.world.province_get_factory_bank(p));
		total += double(state.world.province_get_artisan_bank(p));
		for(int32_t i = 0; i < advanced_province_buildings::list::total; ++i)
			total += double(state.world.province_get_advanced_province_building_private_savings(p, i));
	});
	total += government_purchase_escrow_total();
	total += trade_credit_lender_balance();
	return total;
}

// ===== LOCAL FORK (not upstream) =====
// C0 observation only: snapshot every money pool and every commodity inventory at the day
// boundary. The audit is deliberately aggregate at this stage; it is the reference against
// which the later double-entry transaction kernel will be checked.
static econ_money_snapshot econ_snapshot_money(sys::state& state) {
	econ_money_snapshot s;
	state.world.for_each_market([&](dcon::market_id m) {
		s.market += double(state.world.market_get_stockpile(m, economy::money));
		s.pop_investment += double(state.world.market_get_pop_investments(m));
		s.pop_dividend += double(state.world.market_get_pop_dividends(m));
	});
	state.world.for_each_pop([&](dcon::pop_id p) {
		s.savings += double(state.world.pop_get_savings(p));
	});
	state.world.for_each_nation([&](dcon::nation_id n) {
		if(!state.world.nation_is_valid(n) || state.world.nation_get_owned_province_count(n) == 0)
			return;
		s.treasury += double(state.world.nation_get_treasury(n));
		s.bank += double(state.world.nation_get_national_bank(n));
		s.private_investment += double(state.world.nation_get_private_investment(n));
	});
	s.gov_escrow += government_purchase_escrow_total();
	s.factory_input_escrow += factory_input_escrow_total();
	s.trade_credit += trade_credit_total();
	state.world.for_each_province([&](dcon::province_id p) {
		s.rgo += double(state.world.province_get_rgo_bank(p));
		s.factory += double(state.world.province_get_factory_bank(p));
		s.artisan += double(state.world.province_get_artisan_bank(p));
		for(int32_t i = 0; i < advanced_province_buildings::list::total; ++i)
			s.rent += double(state.world.province_get_advanced_province_building_private_savings(p, i));
	});
	return s;
}

static void econ_closure_day_start(sys::state& state) {
	if(!trace_econ_closure)
		return;
	econ_money_day_open = econ_money_last_close_valid ? econ_money_last_close : econ_snapshot_money(state);
	econ_money_day_open_valid = true;
	if(econ_goods_last_close.size() == size_t(state.world.commodity_size())) {
		econ_goods_day_start = econ_goods_last_close;
	} else {
		econ_goods_day_start.assign(size_t(state.world.commodity_size()), 0.0);
		state.world.for_each_market([&](dcon::market_id m) {
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c != economy::money)
					econ_goods_day_start[size_t(c.index())] += double(state.world.market_get_stockpile(m, c));
			});
		});
	}
	econ_market_day.assign(size_t(state.world.market_size()), market_flow_snapshot{});
	econ_market_good_day.assign(
		size_t(state.world.market_size()) * size_t(state.world.commodity_size()),
		econ_market_good_snapshot{});
}

static void econ_closure_day_end(sys::state& state) {
	if(!trace_econ_closure || !econ_money_day_open_valid)
		return;
	auto const close = econ_snapshot_money(state);
	auto const ymd = state.current_date.to_ymd(state.start_date);

	double market_flow_delta = 0.0;
	double market_expected = 0.0;
	double market_payout = 0.0;
	double market_sales = 0.0;
	double market_buyer = 0.0;
	double market_purchases = 0.0;
	double market_imports = 0.0;
	double market_exports = 0.0;
	double market_gov_receipt = 0.0;
	for(auto const& f : econ_market_day) {
		// The market-flow snapshot is taken before the government settlement stage. That stage
		// credits merchant receipts to the market money pool afterwards, so include it here once.
		market_flow_delta += double(f.money_after) - double(f.money_before) + double(f.gov_receipt);
		market_sales += double(f.sales);
		market_buyer += double(f.buyer_payment);
		market_purchases += double(f.purchases);
		market_imports += double(f.imports);
		market_exports += double(f.exports);
		market_payout += double(f.payout);
		market_gov_receipt += double(f.gov_receipt);
		auto const receipts = economy::pops::buyer_escrow_enabled() ? double(f.buyer_payment) : double(f.sales);
		market_expected += double(f.arb_pos) - double(f.arb_neg) + double(f.exports)
			+ double(f.investments) + double(f.unused_dividends) + receipts + double(f.refund)
			+ double(f.gov_receipt)
			- double(f.imports) - double(f.purchases) - double(f.dividends)
			- double(f.ship_build) - double(f.ship_maint);
	}

	auto const total_delta = close.total() - econ_money_day_open.total();
	auto const market_pool_delta = close.market - econ_money_day_open.market;
	auto const market_pool_residual = market_pool_delta + market_payout - market_flow_delta;
	auto const market_flow_residual = market_flow_delta - market_expected;
	auto const outside_market_delta = total_delta - market_pool_delta;
	auto const unbacked_sales = market_sales - market_buyer;

	fprintf(stderr,
		"ECONMONEY %04d-%02d-%02d total_open=%.6f total_close=%.6f total_delta=%.6f "
		"market=%.6f savings=%.6f treasury=%.6f bank=%.6f escrow=%.6f rgo=%.6f factory=%.6f artisan=%.6f "
		"rent=%.6f private=%.6f popinv=%.6f popdiv=%.6f outside_market_delta=%.6f\n",
		ymd.year, ymd.month, ymd.day,
		econ_money_day_open.total(), close.total(), total_delta,
		close.market - econ_money_day_open.market,
		close.savings - econ_money_day_open.savings,
		close.treasury - econ_money_day_open.treasury,
		close.bank - econ_money_day_open.bank,
		close.gov_escrow - econ_money_day_open.gov_escrow,
		close.rgo - econ_money_day_open.rgo,
		close.factory - econ_money_day_open.factory,
		close.artisan - econ_money_day_open.artisan,
		close.rent - econ_money_day_open.rent,
		close.private_investment - econ_money_day_open.private_investment,
		close.pop_investment - econ_money_day_open.pop_investment,
		close.pop_dividend - econ_money_day_open.pop_dividend,
		outside_market_delta);
	fprintf(stderr,
		"ECONMARKET %04d-%02d-%02d pool_delta=%.6f flow_delta=%.6f flow_residual=%.6f "
		"pool_residual=%.6f unbacked_sales=%.6f sales=%.6f buyer=%.6f purchases=%.6f "
		"imports=%.6f exports=%.6f payout=%.6f gov_receipt=%.6f\n",
		ymd.year, ymd.month, ymd.day, market_pool_delta, market_flow_delta,
		market_flow_residual, market_pool_residual, unbacked_sales, market_sales,
		market_buyer, market_purchases, market_imports, market_exports, market_payout,
		market_gov_receipt);

	double stock_start = 0.0;
	double stock_end = 0.0;
	double production = 0.0;
	double sold_from_stock = 0.0;
	double unsold_direct = 0.0;
	double imports = 0.0;
	double exports = 0.0;
	double consumption = 0.0;
	double spoilage = 0.0;
		// Legacy diagnostic value: it compares previous-close stock with the recorded import/export
		// buffers. Under upstream trade accounting, exported units are not removed from the origin
		// stockpile, so this value is dominated by recorded exports and is not a clearing leak.
		// Use ECONSHADOWSTOCK for the clearing identity and ECONSHADOWSTOCKPOSTTOP for the trade gap.
		double goods_residual = 0.0;
	std::vector<double> goods_end(econ_goods_day_start.size(), 0.0);
	std::vector<std::pair<double, dcon::commodity_id>> top_residual;
	for(uint32_t i = 1; i < state.world.commodity_size() && i < econ_goods_day_start.size(); ++i) {
		dcon::commodity_id c{ dcon::commodity_id::value_base_t(int(i)) };
		double const start = econ_goods_day_start[i];
		double end = 0.0;
		double sold = 0.0;
		double unsold = 0.0;
		double direct_production = 0.0;
		double imp = 0.0;
		double exp = 0.0;
		double cons = 0.0;
		state.world.for_each_market([&](dcon::market_id m) {
			end += double(state.world.market_get_stockpile(m, c));
			auto const supply = double(state.world.market_get_supply(m, c));
			auto const merchants = double(state.world.market_get_stockpile_sales(m, c));
			auto const direct = std::max(0.0, supply - merchants);
			direct_production += direct;
			auto const p_sell = std::clamp(double(state.world.market_get_actual_probability_to_sell(m, c)), 0.0, 1.0);
			sold += merchants * p_sell;
			unsold += direct * (1.0 - p_sell);
			imp += double(state.world.market_get_import(m, c));
			exp += double(state.world.market_get_export(m, c));
			cons += double(state.world.market_get_consumption(m, c));
		});
		auto const daily_loss = double(daily_spoilage());
		auto const pre_spoil_factor = std::max(1e-12, 1.0 - daily_loss);
		auto const pre_spoil_end = end / pre_spoil_factor;
		auto const spoil = pre_spoil_end - end;
		auto const residual = pre_spoil_end - (start - sold + unsold + imp - exp);
		stock_start += start;
		stock_end += end;
		goods_end[i] = end;
		production += direct_production;
		sold_from_stock += sold;
		unsold_direct += unsold;
		imports += imp;
		exports += exp;
		consumption += cons;
		spoilage += spoil;
		goods_residual += residual;
		if(std::abs(residual) > 1.0)
			top_residual.emplace_back(residual, c);
	}
	fprintf(stderr,
		"ECONGOODS %04d-%02d-%02d stock_open=%.6f stock_close=%.6f stock_delta=%.6f "
		"production=%.6f sold_stock=%.6f unsold_direct=%.6f imports=%.6f exports=%.6f "
		"consumption=%.6f spoilage=%.6f residual=%.6f\n",
		ymd.year, ymd.month, ymd.day, stock_start, stock_end, stock_end - stock_start,
		production, sold_from_stock, unsold_direct, imports, exports, consumption,
		spoilage, goods_residual);
	if(!top_residual.empty()) {
		std::sort(top_residual.begin(), top_residual.end(), [](auto const& a, auto const& b) {
			return std::abs(a.first) > std::abs(b.first);
		});
		fprintf(stderr, "ECONGOODTOP %04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
		for(size_t k = 0; k < top_residual.size() && k < 3; ++k) {
			auto const name = text::produce_simple_string(state, state.world.commodity_get_name(top_residual[k].second));
			fprintf(stderr, " %s=%.6f", name.c_str(), top_residual[k].first);
		}
		fprintf(stderr, "\n");
	}

	// LOCAL TRACE: compare the canonical cleared quantity with the quantity the market
	// recorded as sold. This is the transaction-level version of the shadow summary below.
	// It is read-only and only runs when ALICE_TRACE_ECON_CLOSURE is enabled.
	{
		double supply_qty = 0.0;
		double merchant_qty = 0.0;
		double cleared_qty = 0.0;
		double sold_qty = 0.0;
		double merchant_sold_qty = 0.0;
		double direct_sold_qty = 0.0;
		double direct_unsold_qty = 0.0;
		double cleared_value = 0.0;
		double sales_value = 0.0;
		double merchant_sold_value = 0.0;
		double direct_sold_value = 0.0;
		double seller_gap_qty = 0.0;
		double seller_value_gap = 0.0;
		struct transaction_gap {
			double value_gap = 0.0;
			dcon::market_id market{};
			dcon::commodity_id commodity{};
		};
		std::vector<transaction_gap> top_gaps;
		auto const commodity_stride = size_t(state.world.commodity_size());
		state.world.for_each_market([&](dcon::market_id m) {
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const idx = size_t(m.index()) * commodity_stride + size_t(c.index());
				if(idx >= econ_market_good_day.size())
					return;
				auto const& row = econ_market_good_day[idx];
				if(!(row.price > 0.f) || !std::isfinite(row.sold_qty) || !std::isfinite(row.cleared_qty)
					|| !std::isfinite(row.supply_qty) || !std::isfinite(row.merchant_qty)
					|| !std::isfinite(row.sales_value) || !std::isfinite(row.price))
					return;
				auto const row_cleared_value = double(row.cleared_qty) * double(row.price);
				auto const row_sales_value = double(row.sales_value);
				auto const row_value_gap = row_cleared_value - row_sales_value;
				auto const row_merchant_sold = double(row.merchant_sold_qty);
				auto const row_direct_sold = double(row.direct_sold_qty);
				auto const row_price = double(row.price);
				supply_qty += double(row.supply_qty);
				merchant_qty += double(row.merchant_qty);
				cleared_qty += double(row.cleared_qty);
				sold_qty += double(row.sold_qty);
				merchant_sold_qty += row_merchant_sold;
				direct_sold_qty += row_direct_sold;
				direct_unsold_qty += double(row.direct_unsold_qty);
				cleared_value += row_cleared_value;
				sales_value += row_sales_value;
				merchant_sold_value += row_merchant_sold * row_price;
				direct_sold_value += row_direct_sold * row_price;
				seller_gap_qty += double(row.cleared_qty) - row_merchant_sold - row_direct_sold;
				seller_value_gap += (double(row.cleared_qty) - row_merchant_sold - row_direct_sold) * row_price;
				if(std::abs(row_value_gap) > 1.0)
					top_gaps.push_back({ row_value_gap, m, c });
			});
		});
		fprintf(stderr,
			"ECONSHADOWGOODS %04d-%02d-%02d supply_qty=%.6f merchant_qty=%.6f "
			"cleared_qty=%.6f sold_qty=%.6f merchant_sold_qty=%.6f direct_sold_qty=%.6f "
			"direct_unsold_qty=%.6f cleared_value=%.6f sales_value=%.6f "
			"merchant_sold_value=%.6f direct_sold_value=%.6f "
			"qty_gap=%.6f value_gap=%.6f seller_gap_qty=%.6f seller_value_gap=%.6f\n",
			ymd.year, ymd.month, ymd.day, supply_qty, merchant_qty, cleared_qty, sold_qty,
			merchant_sold_qty, direct_sold_qty, direct_unsold_qty, cleared_value, sales_value,
			merchant_sold_value, direct_sold_value, cleared_qty - sold_qty,
			cleared_value - sales_value, seller_gap_qty, seller_value_gap);
		if(!top_gaps.empty()) {
			std::sort(top_gaps.begin(), top_gaps.end(), [](auto const& a, auto const& b) {
				return std::abs(a.value_gap) > std::abs(b.value_gap);
			});
			fprintf(stderr, "ECONSHADOWTOP %04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
			for(size_t k = 0; k < top_gaps.size() && k < 3; ++k) {
				auto const name = text::produce_simple_string(state, state.world.commodity_get_name(top_gaps[k].commodity));
				fprintf(stderr, " %d:%s=%.6f", int(top_gaps[k].market.index()), name.c_str(), top_gaps[k].value_gap);
			}
			fprintf(stderr, "\n");
		}
	}

	// LOCAL TRACE: split the stock identity into the part the clearing pass actually changes and
	// the part that arrives from the day boundary (imports/exports and any other stock transfer).
	// The old ECONGOODS formula mixed a previous-close stock with a post-import clearing stock, so
	// it could not distinguish a real inventory leak from a trace timing error.
	{
		double stock_before_clear_qty = 0.0;
		double stock_after_clear_qty = 0.0;
		double spoiled_qty = 0.0;
		double clearing_stock_gap = 0.0;
		double post_clear_stock_gap = 0.0;
		struct stock_gap {
			double gap = 0.0;
			dcon::market_id market{};
			dcon::commodity_id commodity{};
		};
		std::vector<stock_gap> top_stock_gaps;
		std::vector<stock_gap> top_post_clear_gaps;
		auto const commodity_stride = size_t(state.world.commodity_size());
		state.world.for_each_market([&](dcon::market_id m) {
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const idx = size_t(m.index()) * commodity_stride + size_t(c.index());
				if(idx >= econ_market_good_day.size())
					return;
				auto const& row = econ_market_good_day[idx];
				if(!std::isfinite(row.stock_before_clear) || !std::isfinite(row.stock_after_clear)
					|| !std::isfinite(row.spoiled_qty) || !std::isfinite(row.merchant_sold_qty)
					|| !std::isfinite(row.direct_unsold_qty))
					return;
				auto const actual_pre_spoil = double(row.stock_after_clear) + double(row.spoiled_qty);
				auto const expected_pre_spoil = double(row.stock_before_clear)
					- double(row.merchant_sold_qty) + double(row.direct_unsold_qty);
				auto const gap = actual_pre_spoil - expected_pre_spoil;
				auto const post_clear_gap = double(state.world.market_get_stockpile(m, c)) - double(row.stock_after_clear);
				stock_before_clear_qty += double(row.stock_before_clear);
				stock_after_clear_qty += double(row.stock_after_clear);
				spoiled_qty += double(row.spoiled_qty);
				clearing_stock_gap += gap;
				post_clear_stock_gap += post_clear_gap;
				if(std::abs(gap) > 1.0)
					top_stock_gaps.push_back({ gap, m, c });
				if(std::abs(post_clear_gap) > 1.0)
					top_post_clear_gaps.push_back({ post_clear_gap, m, c });
			});
		});
		auto const open_to_clear_gap = stock_before_clear_qty - stock_start - imports + exports;
		fprintf(stderr,
			"ECONSHADOWSTOCK %04d-%02d-%02d stock_open=%.6f stock_before_clear=%.6f "
			"stock_after_clear=%.6f stock_close=%.6f spoiled=%.6f clearing_gap=%.6f "
			"open_to_clear_gap=%.6f post_clear_gap=%.6f\n",
			ymd.year, ymd.month, ymd.day, stock_start, stock_before_clear_qty,
			stock_after_clear_qty, stock_after_clear_qty + post_clear_stock_gap, spoiled_qty,
			clearing_stock_gap, open_to_clear_gap, post_clear_stock_gap);
		if(!top_stock_gaps.empty()) {
			std::sort(top_stock_gaps.begin(), top_stock_gaps.end(), [](auto const& a, auto const& b) {
				return std::abs(a.gap) > std::abs(b.gap);
			});
			fprintf(stderr, "ECONSHADOWSTOCKTOP %04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
			for(size_t k = 0; k < top_stock_gaps.size() && k < 3; ++k) {
				auto const name = text::produce_simple_string(state, state.world.commodity_get_name(top_stock_gaps[k].commodity));
				fprintf(stderr, " %d:%s=%.6f", int(top_stock_gaps[k].market.index()), name.c_str(), top_stock_gaps[k].gap);
			}
			fprintf(stderr, "\n");
		}
		if(!top_post_clear_gaps.empty()) {
			std::sort(top_post_clear_gaps.begin(), top_post_clear_gaps.end(), [](auto const& a, auto const& b) {
				return std::abs(a.gap) > std::abs(b.gap);
			});
			fprintf(stderr, "ECONSHADOWSTOCKPOSTTOP %04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
			for(size_t k = 0; k < top_post_clear_gaps.size() && k < 3; ++k) {
				auto const name = text::produce_simple_string(state, state.world.commodity_get_name(top_post_clear_gaps[k].commodity));
				fprintf(stderr, " %d:%s=%.6f", int(top_post_clear_gaps[k].market.index()), name.c_str(), top_post_clear_gaps[k].gap);
			}
			fprintf(stderr, "\n");
		}
	}

	// LOCAL TRACE: one-day shadow transaction summary. It reconstructs the buyer value by
	// category and compares it with the cash that the settlement pass actually received, plus
	// the producer payout recorded by the same pass. No economic state is written here.
	{
		double demand_qty = 0.0;
		double cleared_qty = 0.0;
		double bought_qty = 0.0;
		double demand_value = 0.0;
		double cleared_value = 0.0;
		double bought_value = 0.0;
		double untagged_value = 0.0;
		double army_value = 0.0;
		double navy_value = 0.0;
		double gov_construction_value = 0.0;
		double gov_stockpile_value = 0.0;
		double private_construction_value = 0.0;
		double intermediate_value = 0.0;
		double trade_value = 0.0;
		double category_sum_value = 0.0;
		double residual_value = 0.0;
		double over_tagged_qty = 0.0;
		state.world.for_each_market([&](dcon::market_id m) {
			auto const sid = state.world.market_get_zone_from_local_market(m);
			auto const owner = state.world.state_instance_get_nation_from_state_ownership(sid);
			auto const private_scale = owner
				? double(state.world.nation_get_private_investment_effective_fraction(owner)) : 1.0;
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const price = double(state.world.market_get_price(m, c));
				auto const probability = std::clamp(double(state.world.market_get_actual_probability_to_buy(m, c)), 0.0, 1.0);
				auto const demand = double(state.world.market_get_demand(m, c));
				if(!std::isfinite(price) || !std::isfinite(probability) || !std::isfinite(demand) || price <= 0.0 || demand <= 0.0)
					return;
				auto const army = double(state.world.market_get_army_demand(m, c));
				auto const navy = double(state.world.market_get_navy_demand(m, c));
				auto const gov_construction = double(state.world.market_get_government_construction_demand(m, c));
				auto const gov_stockpile = double(state.world.market_get_government_stockpile_demand(m, c));
				auto const private_construction = double(state.world.market_get_private_construction_demand(m, c)) * private_scale;
				auto const intermediate = double(state.world.market_get_intermediate_demand(m, c));
				auto const trade = double(economy::trade_demand(state, m, c));
				auto const tagged = army + navy + gov_construction + gov_stockpile + private_construction + intermediate + trade;
				auto const untagged = std::max(0.0, demand - tagged);
				auto const over_tagged = std::max(0.0, tagged - demand);
				auto const cleared = double(state.world.market_get_consumption(m, c));
				auto const cleared_share = demand > 0.0 ? cleared / demand : 0.0;
				auto const value = demand * price;
				auto const bought = value * probability;
				demand_qty += demand;
				cleared_qty += cleared;
				bought_qty += demand * probability;
				demand_value += value;
				cleared_value += cleared * price;
				bought_value += bought;
				untagged_value += untagged * price * cleared_share;
				army_value += army * price * cleared_share;
				navy_value += navy * price * cleared_share;
				gov_construction_value += gov_construction * price * cleared_share;
				gov_stockpile_value += gov_stockpile * price * cleared_share;
				private_construction_value += private_construction * price * cleared_share;
				intermediate_value += intermediate * price * cleared_share;
				trade_value += trade * price * cleared_share;
				over_tagged_qty += over_tagged;
			});
		});
		category_sum_value = untagged_value + army_value + navy_value + gov_construction_value
			+ gov_stockpile_value + private_construction_value + intermediate_value + trade_value;
		residual_value = cleared_value - category_sum_value;
		double sales_value = 0.0;
		double buyer_escrow = 0.0;
		double seller_payout = 0.0;
		for(auto const& f : econ_market_day) {
			sales_value += double(f.sales);
			buyer_escrow += double(f.buyer_payment);
			seller_payout += double(f.payout);
		}
		double household_cash = 0.0;
		state.world.for_each_market([&](dcon::market_id m) {
			household_cash += double(economy::pops::market_consumption_spending(m));
		});
		fprintf(stderr,
			"ECONSHADOW %04d-%02d-%02d demand_qty=%.6f cleared_qty=%.6f bought_qty=%.6f "
			"demand_value=%.6f cleared_value=%.6f bought_value=%.6f "
			"sales_value=%.6f household_cash=%.6f buyer_escrow=%.6f seller_payout=%.6f "
			"untagged_value=%.6f army_value=%.6f navy_value=%.6f govcon_value=%.6f govstock_value=%.6f "
			"privatecon_value=%.6f intermediate_value=%.6f trade_value=%.6f "
			"category_sum_value=%.6f residual_value=%.6f over_tagged_qty=%.6f\n",
			ymd.year, ymd.month, ymd.day, demand_qty, cleared_qty, bought_qty,
			demand_value, cleared_value, bought_value,
			sales_value, household_cash, buyer_escrow, seller_payout,
			untagged_value, army_value, navy_value, gov_construction_value, gov_stockpile_value,
			private_construction_value, intermediate_value, trade_value, category_sum_value,
			residual_value, over_tagged_qty);
	}
	fflush(stderr);

	std::fill(econ_market_day.begin(), econ_market_day.end(), market_flow_snapshot{});
	econ_goods_day_start.clear();
	econ_money_last_close = close;
	econ_money_last_close_valid = true;
	econ_goods_last_close = std::move(goods_end);
	econ_money_day_open_valid = false;
}
// LOCAL TRACE (ALICE_TRACE_WAGE_CONSERVATION=1): compare the wage credits paid to pops with the
// wage debits taken from producer banks on the same day.
static bool const wage_conservation_trace = []() {
	auto s = std::getenv("ALICE_TRACE_WAGE_CONSERVATION");
	return s && std::atoi(s) != 0;
}();
static double wage_credit_day = 0.0;
static double wage_debit_day = 0.0;
static double wage_actual_day = 0.0;
static float wage_payout_scale = 1.f;

// LOCAL EXPERIMENT (ALICE_EXP_WAGE_CONSERVATION=1): make the wage debited from producer banks follow
// the wage credited to pops. Yesterday's credit/debit ratio scales today's producer wage bill, so the
// two flows stay within one day of each other instead of differing by 3-4 orders of magnitude.
static bool const wage_conservation = []() {
	auto s = std::getenv("ALICE_EXP_WAGE_CONSERVATION");
	return s && std::atoi(s) != 0;
}();
static double wage_credit_prev = 0.0;
static double wage_debit_prev = 0.0;
// LOCAL EXPERIMENT: explicit bounded producer credit. When wage conservation would push a producer
// bank below -limit, the wage payment is capped at the limit instead of creating unbounded debt.
static bool const wage_credit_bound = []() {
	auto e = std::getenv("ALICE_EXP_WAGE_CREDIT_LIMIT");
	return e && std::atoi(e) != 0;
}();
static float const wage_credit_limit = []() {
	auto e = std::getenv("ALICE_WAGE_CREDIT_LIMIT");
	return e ? std::clamp(float(std::atof(e)), 0.f, 1e9f) : 5000000.f;
}();
static std::vector<float> province_wage_debit_cache;

static void money_ledger_mark(sys::state& state, char const* tag) {
	if(!money_ledger_trace)
		return;
	static double prev = 0.0;
	static double prev_wide = 0.0;
	static bool has_prev = false;
	auto const now = money_pool_total(state);
	auto const now_wide = money_pool_total_wide(state);
	if(!has_prev) {
		has_prev = true;
		prev = now;
		prev_wide = now_wide;
		return;
	}
	auto const delta = now - prev;
	auto const delta_wide = now_wide - prev_wide;
	auto const ymd = state.current_date.to_ymd(state.start_date);
	static int32_t prev_day_key = -1;
	static double day_open = 0.0;
	static double day_open_wide = 0.0;
	int32_t const day_key = int32_t(ymd.year) * 10000 + int32_t(ymd.month) * 100 + int32_t(ymd.day);
	if(prev_day_key >= 0 && day_key != prev_day_key) {
		fprintf(stderr, "MONEYDAY %04d-%02d-%02d net=%+.6f close=%.6f wide=%+.6f wide_close=%.6f\n",
			ymd.year, ymd.month, ymd.day, now - day_open, now, now_wide - day_open_wide, now_wide);
		fflush(stderr);
	}
	if(day_key != prev_day_key) {
		prev_day_key = day_key;
		day_open = now;
		day_open_wide = now_wide;
	}
	if(std::abs(delta) > 1.0 || std::abs(delta_wide) > 1.0) {
		fprintf(stderr, "MONEYLEDGER %04d-%02d-%02d %-34s total=%.6f delta=%+.6f wide=%.6f delta_wide=%+.6f\n",
			ymd.year, ymd.month, ymd.day, tag, now, delta, now_wide, delta_wide);
	}
	prev = now;
	prev_wide = now_wide;
}

static void set_profile_point(sys::state& state, std::string name) {
	nan_watch_scan(state, name.c_str());
	money_ledger_mark(state, name.c_str());
	/*
	nation_monetary_breakdown data{};
	state.world.for_each_nation([&](auto n) {
		auto money_pools = economy::breakdown_nation_monetary_structure(state, n);
		data.total += money_pools.total;
		data.artisans += money_pools.artisans;
		data.bank += money_pools.bank;
		data.educators += money_pools.educators;
		data.factory += money_pools.factory;
		data.investment_pool += money_pools.investment_pool;
		data.landlords += money_pools.landlords;
		data.market += money_pools.market;
		data.nation += money_pools.nation;
		data.pops += money_pools.pops;
		data.ports += money_pools.ports;
		data.rgo += money_pools.rgo;
	});
	auto it = total_history_per_label.find(name);
	if(it == total_history_per_label.end()) {
		if(columns == 0) {
			fprintf(pf, "%s", name.c_str());
		} else {
			fprintf(pf, ";%s", name.c_str());
		}
		total_history_per_label[name] = 0.f;
		columns++;
	} else {
		if(!no_more_columns) {
			fprintf(pf, "\n");
			no_more_columns = true;
		}
		auto diff = data.total - previous_total;
		auto diff_diff = diff - it->second;
		std::string logged_data = name + "\n"
			+ std::to_string(data.total) + ","
			+ std::to_string(data.nation) + ","
			+ std::to_string(data.bank) + ","
			+ std::to_string(data.investment_pool) + ","
			+ std::to_string(data.rgo) + ","
			+ std::to_string(data.factory) + ","
			+ std::to_string(data.market) + ","
			+ std::to_string(data.artisans) + ","
			+ std::to_string(data.ports) + ","
			+ std::to_string(data.landlords) + ","
			+ std::to_string(data.educators) + ","
			+ std::to_string(data.pops) + "\n"
			+ std::to_string(int(diff_diff)) + "\n";
			//+ "RGO sales: "+ std::to_string(int(data.rgo_sales)) + "\n"
			//+ "RGO wages: "+ std::to_string(int(data.rgo_wages)) + "\n"
			//+ "POP wages: "+ std::to_string(int(data.pops_wages)) + "\n"
			//+ "POP purchase goods: "+ std::to_string(int(data.pops_spending_life + data.pops_spending_everyday + data.pops_spending_luxury)) + "\n"
			//+ "POP education: " + std::to_string(int(data.pops_cashback_education)) + "/" + std::to_string(int(data.pops_spending_education)) + "\n"
			//+ "POP housing: " + std::to_string(int(data.pops_cashback_housing)) + "/" + std::to_string(int(data.pops_spending_housing)) + "\n"
		;
		if(abs(diff_diff) > 0.5f) {
			//state.console_log(logged_data);
		} else {
			//state.console_log(name + " OK!");
		}
		previous_total = data.total;
		total_history_per_label[name] = diff;

		column = (column + 1) % columns;
		if(column == 0) {
			fprintf(pf, "%f\n", data.total);
		} else {
			fprintf(pf, "%f;", data.total);
		}
	}
	
	*/
	//total_history = data.total;

	/*
	ve::fp_vector total_nations {};
	ve::fp_vector total_markets {};
	ve::fp_vector total_pops{};
	state.world.execute_serial_over_pop([&](auto ids) {
		total_pops = total_pops + state.world.pop_get_savings(ids);
	});
	state.world.execute_serial_over_market([&](auto ids) {
		total_markets = total_markets + state.world.market_get_stockpile(ids, money);
	});
	state.world.execute_serial_over_nation([&](auto ids) {
		total_nations = total_nations + state.world.nation_get_stockpiles(ids, money);
	});
	auto total = total_nations + total_markets + total_pops;
	auto diff = total.reduce() - total_history;
	total_history = total.reduce();
	
	std::string logged_data = name + "\n" + std::to_string(total.reduce()) + "," + std::to_string(total_pops.reduce()) + ","  + std::to_string(total_markets.reduce()) + "," + std::to_string(total_nations.reduce())  + "\n" + std::to_string(int(diff / 1000.f)) + "\n";
	state.console_log(logged_data);
	*/


	//printf("%f,%f,%f\n", total_pops.reduce(), total_markets.reduce(), total_nations.reduce());

	// fprintf(pf, (name + ",%llu\n").c_str(), GetTicks());
}

void decay_government_stockpiles(sys::state& state) {
	state.world.execute_serial_over_market([&](auto markets) {
		auto states = state.world.market_get_zone_from_local_market(markets);
		auto capitals = state.world.state_instance_get_capital(states);
		auto controllers = state.world.state_instance_get_nation_from_state_control(states);
		auto capital_control = state.world.province_get_control_ratio(capitals);
		for_each_commodity_no_money(state, [&](dcon::commodity_id com_id) {
			auto current_stockpiles = state.world.market_get_government_stockpile(markets, com_id);
			auto decay = current_stockpiles * government_stockpile_spoilage * (2.0f - capital_control);
			auto new_stockpiles = current_stockpiles - decay;
			ve::apply([&](dcon::nation_id controller, dcon::market_id market, float decay_amount) {
				if(controller) {
					subtract_government_stockpile(state, controller, market, com_id, decay_amount);
				}
				else {
					subtract_rebel_stockpile(state, market, com_id, decay_amount);
				}
			}, controllers, markets, decay);
		});
	});
}

void daily_update(sys::state& state, bool presimulation, float presimulation_stage, int date_offset) {
	presimulation_update_active = presimulation;
	if(gov_purchase_settlement && !presimulation) {
		auto const nation_count = size_t(state.world.nation_size());
		if(gov_purchase_escrow.size() != nation_count)
			gov_purchase_escrow.assign(nation_count, 0.0);
		else
			std::fill(gov_purchase_escrow.begin(), gov_purchase_escrow.end(), 0.0);
	}
	trace_gov_cash_day_start(state);
	sanity_check(state);

	wage_credit_day = 0.0;
	wage_debit_day = 0.0;
	wage_actual_day = 0.0;
	if(trace_econ_closure && (!presimulation || trace_econ_closure_presim))
		econ_closure_day_start(state);

	set_profile_point(state, "start");

	update_yesterday_govt_stockpiles_cache(state);

	update_government_stockpile_market_demand_weights(state); // Functions will later will use these calculated values

	

	/* initialization parallel block */

	concurrency::parallel_for(0, 10, [&](int32_t index) {
		switch(index) {
		case 0:
			populate_navy_consumption(state);
			break;
		case 1:
			populate_government_stockpile_demand(state);
			break;
		case 2:
			populate_army_consumption(state);
			break;
		case 3:
			state.world.for_each_pop_type([&](dcon::pop_type_id t) {
				state.world.execute_serial_over_market([&](auto nids) {
					state.world.market_set_everyday_needs_costs(nids, t, ve::fp_vector{});
				});
			});
			break;
		case 4:
			state.world.for_each_pop_type([&](dcon::pop_type_id t) {
				state.world.execute_serial_over_market([&](auto nids) {
					state.world.market_set_luxury_needs_costs(nids, t, ve::fp_vector{});
				});
			});
			break;
		case 5:
			state.world.for_each_pop_type([&](dcon::pop_type_id t) {
				state.world.execute_serial_over_market([&](auto nids) {
					state.world.market_set_life_needs_costs(nids, t, ve::fp_vector{});
				});
			});
			break;
		case 6:
			state.world.execute_serial_over_nation([&](auto id) {
				state.world.nation_set_subsidy_token_total(id, 0.f);
			});
			break;
		case 7:
			state.world.execute_serial_over_nation([&](auto ids) {
				auto treasury = state.world.nation_get_treasury(ids);
				state.world.nation_set_last_treasury(ids, treasury);
			});
			break;
		case 8:
			populate_private_construction_consumption(state);
			break;
		case 9:
			update_factory_triggered_modifiers(state);
			break;
		}
	});

	set_profile_point(state, "init1");

	auto export_tariff_buffer = state.world.market_make_vectorizable_float_buffer();
	auto import_tariff_buffer = state.world.market_make_vectorizable_float_buffer();
	auto coastal_capital_buffer = ve::vectorizable_buffer<dcon::province_id, dcon::state_instance_id>(state.world.state_instance_size());
	auto state_naval_trade_is_blockaded = ve::vectorizable_buffer<float, dcon::state_instance_id>(state.world.state_instance_size());
	auto market_leader = ve::vectorizable_buffer<dcon::nation_id, dcon::nation_id>(state.world.nation_size());

	set_profile_point(state, "create_buffers");

	concurrency::parallel_for(0, 6, [&](int32_t index) {
		switch(index) {
		case 0:
			state.world.execute_serial_over_market([&](auto ids) {
				auto sids = state.world.market_get_zone_from_local_market(ids);
				auto nids = state.world.state_instance_get_nation_from_state_ownership(sids);
				ve::apply([&](auto nid, auto mid) {
					import_tariff_buffer.set(mid, effective_tariff_import_rate(state, nid, mid));
				}, nids, ids);
			});
			break;
		case 1:
			state.world.execute_serial_over_market([&](auto ids) {
				auto sids = state.world.market_get_zone_from_local_market(ids);
				auto nids = state.world.state_instance_get_nation_from_state_ownership(sids);
				ve::apply([&](auto nid, auto mid) {
					export_tariff_buffer.set(mid, effective_tariff_export_rate(state, nid, mid));
				}, nids, ids);
			});
			break;
		case 2:
			state.world.execute_serial_over_state_instance([&](auto ids) {
				auto capitals = ve::apply([&](auto sid) {
					return province::state_get_coastal_capital(state, sid);
				}, ids);
				coastal_capital_buffer.set(ids, capitals);
			});
			break;
		case 3:
			state.world.for_each_nation([&](auto ids) {
				market_leader.set(ids, nations::get_market_leader(state, ids));
			});
			break;
		case 4:
			populate_government_construction_consumption(state);
			break;
		case 5:
			decay_government_stockpiles(state);
			break;
		
		}
	});

	// LOCAL EXPERIMENT (ALICE_EXP_FUNDED_SUBSIDY=1): pay the per-unit production subsidy out of the
	// national treasury instead of minting it. Today the three payout sites below add
	// `last_token_price * effective_output` to a sector bank with no debit anywhere (M5 S11: 38
	// sector-bank writes, none reads the treasury), so the subsidy budget is money creation. The
	// rolling effect is a closed loop: nominal budget -> token price -> new money -> prices ->
	// nominal budget. This makes each payment draw on an actual source, capped by what the treasury
	// holds, which is an accounting constraint rather than a policy cap. Default 0 keeps upstream.
	static bool const funded_subsidy = []() {
		auto s = std::getenv("ALICE_EXP_FUNDED_SUBSIDY");
		return s ? std::atoi(s) != 0 : true;
	}();

	/*



	Subsidy tokens are  granted per effective produced unit to encourage actual production rather than raw employment or size.
	Here we calculate their amount and pay them out immediately.
	It might generate or delete a certain amount of money as production volume
	changes all the time but it would be the most efficient way to start and introduced leaks are not that bad.

	*/

	province::for_each_nation_owned_province_parallel_over_nation(state, [&](dcon::nation_id nation, dcon::province_id province) {
		auto area = state.world.province_get_state_membership(province);
		state.world.province_for_each_factory_location(province, [&](dcon::factory_location_id factory_location) {
			auto factory = state.world.factory_location_get_factory(factory_location);
			auto building_type = state.world.factory_get_building_type(factory);
			auto output_type = state.world.factory_type_get_output(building_type);
			auto priority = state.world.nation_get_production_directive(nation, production_directives::to_key(state, output_type));
			auto priority_local = state.world.state_instance_get_production_directive(area, production_directives::to_key(state, output_type));
			if(priority || priority_local) {
				auto base_output = state.world.factory_type_get_output_amount(building_type);
				auto factory_output = state.world.factory_get_output(factory);
				auto effective_output = factory_output / base_output;
				auto tokens = state.world.nation_get_subsidy_token_total(nation);
				state.world.nation_set_subsidy_token_total(nation, tokens + effective_output);

				auto current_money = state.world.province_get_factory_bank(province);
				auto last_token_price = state.world.nation_get_subsidy_token_price(nation);
				auto subsidy_pay = last_token_price * effective_output;
				if(funded_subsidy) {
					auto const treasury_now = state.world.nation_get_treasury(nation);
					subsidy_pay = std::min(subsidy_pay, std::max(0.f, treasury_now));
					state.world.nation_set_treasury(nation, treasury_now - subsidy_pay);
				}
				state.world.province_set_factory_bank(province, current_money + subsidy_pay);
			}
		});
	});

	province::for_each_nation_owned_province_parallel_over_nation(state, [&](dcon::nation_id nation, dcon::province_id province) {
		state.world.for_each_commodity([&](auto cid) {
			auto base_output = state.world.commodity_get_rgo_amount(cid);
			if(base_output == 0.f) return;

			auto area = state.world.province_get_state_membership(province);
			auto priority = state.world.nation_get_production_directive(nation, production_directives::to_key(state, cid));
			auto priority_local = state.world.state_instance_get_production_directive(area, production_directives::to_key(state, cid));

			if(priority || priority_local) {
				auto rgo_output = state.world.province_get_rgo_output(province, cid);
				auto effective_output = rgo_output / base_output;
				auto tokens = state.world.nation_get_subsidy_token_total(nation);
				state.world.nation_set_subsidy_token_total(nation, tokens + effective_output);

				auto current_money = state.world.province_get_rgo_bank(province);
				auto last_token_price = state.world.nation_get_subsidy_token_price(nation);
				auto subsidy_pay = last_token_price * effective_output;
				if(funded_subsidy) {
					auto const treasury_now = state.world.nation_get_treasury(nation);
					subsidy_pay = std::min(subsidy_pay, std::max(0.f, treasury_now));
					state.world.nation_set_treasury(nation, treasury_now - subsidy_pay);
				}
				state.world.province_set_rgo_bank(province, current_money + subsidy_pay);
			}
		});
	});

	province::for_each_nation_owned_province_parallel_over_nation(state, [&](dcon::nation_id nation, dcon::province_id province) {
		state.world.for_each_commodity([&](auto cid) {
			auto base_output = state.world.commodity_get_artisan_output_amount(cid);
			if(base_output == 0.f) return;
			auto area = state.world.province_get_state_membership(province);
			auto priority = state.world.nation_get_production_directive(nation, production_directives::to_key(state, cid));
			auto priority_local = state.world.state_instance_get_production_directive(area, production_directives::to_key(state, cid));
			if(priority || priority_local) {
				auto output = state.world.province_get_artisan_actual_production(province, cid);
				auto effective_output = output / base_output;
				auto tokens = state.world.nation_get_subsidy_token_total(nation);
				state.world.nation_set_subsidy_token_total(nation, tokens + effective_output);

				auto current_money = state.world.province_get_artisan_bank(province);
				auto last_token_price = state.world.nation_get_subsidy_token_price(nation);
				auto subsidy_pay = last_token_price * effective_output;
				if(funded_subsidy) {
					auto const treasury_now = state.world.nation_get_treasury(nation);
					subsidy_pay = std::min(subsidy_pay, std::max(0.f, treasury_now));
					state.world.nation_set_treasury(nation, treasury_now - subsidy_pay);
				}
				state.world.province_set_artisan_bank(province, current_money + subsidy_pay);
			}
		});
	});

	if(presimulation) {
		state.world.execute_serial_over_province([&](auto pid) {
			state.world.province_set_artisan_bank(pid, 0.f);
			state.world.province_set_factory_bank(pid, 0.f);
		});
	}

	if(state.trade_route_cached_values_out_of_date) {
		state.trade_route_cached_values_out_of_date = false;

		ankerl::unordered_dense::map<int32_t, bool> direct_block;
		ankerl::unordered_dense::map<int32_t, bool> trade_closed;
		ankerl::unordered_dense::map<int32_t, bool> direct_no_tariffs;
		ankerl::unordered_dense::map<int32_t, bool> no_tariffs;

		// US3AC9. Wartime embargoes

		state.world.for_each_war([&](auto war) {
			state.world.war_for_each_war_participant(war, [&](auto attacker_candidate) {
				if(!state.world.war_participant_get_is_attacker(attacker_candidate)) return;
				auto attacker = state.world.war_participant_get_nation(attacker_candidate);

				state.world.war_for_each_war_participant(war, [&](auto defender_candidate) {
					if(state.world.war_participant_get_is_attacker(defender_candidate)) return;
					auto defender = state.world.war_participant_get_nation(defender_candidate);

					auto index_pair = attacker.index() * state.world.nation_size() + defender.index();
					auto index_pair_T = defender.index() * state.world.nation_size() + attacker.index();
					direct_block[index_pair] = true;
					direct_block[index_pair_T] = true;
				});
			});
		});

		// US3AC10. diplomatic embargos
		state.world.for_each_unilateral_relationship([&](auto rel) {
			if(state.world.unilateral_relationship_get_embargo(rel)) {
				dcon::nation_id source = state.world.unilateral_relationship_get_source(rel);
				dcon::nation_id target = state.world.unilateral_relationship_get_target(rel);

				auto index_pair = source.index() * state.world.nation_size() + target.index();
				auto index_pair_T = target.index() * state.world.nation_size() + source.index();

				direct_block[index_pair] = true;
				direct_block[index_pair_T] = true;
			}
		});

		// US3AC11. US3AC12. sphere joins market leader
		state.world.for_each_nation([&](auto A) {
			dcon::nation_id market_leader_A = market_leader.get(A);
			state.world.for_each_nation([&](auto B) {
				dcon::nation_id market_leader_B = market_leader.get(B);
				int32_t base_pair = A.index() * state.world.nation_size() + B.index();

				int32_t indices[3]{
					market_leader_A.index() * int32_t(state.world.nation_size()) + market_leader_B.index(),
					market_leader_A.index() * int32_t(state.world.nation_size()) + B.index(),
					A.index() * int32_t(state.world.nation_size()) + market_leader_B.index(),
				};

				if(market_leader_A && market_leader_B) {
					if(direct_block.find(indices[0]) != direct_block.end()) {
						trade_closed[base_pair] = true;
					}
				}
				if(market_leader_A) {
					if(direct_block.find(indices[1]) != direct_block.end()) {
						trade_closed[base_pair] = true;
					}
				}
				if(market_leader_B) {
					if(direct_block.find(indices[2]) != direct_block.end()) {
						trade_closed[base_pair] = true;
					}
				}

				{
					if(direct_block.find(base_pair) != direct_block.end()) {
						trade_closed[base_pair] = true;
					}
				}
			});
		});

		// US3AC15. Equal/unequal trade treaties
		state.world.for_each_unilateral_relationship([&](auto rel) {
			if(state.world.unilateral_relationship_get_no_tariffs_until(rel)) {
				dcon::nation_id n1 = state.world.unilateral_relationship_get_source(rel);
				dcon::nation_id n2 = state.world.unilateral_relationship_get_target(rel);

				auto index_pair = n1.index() * state.world.nation_size() + n2.index();
				direct_no_tariffs[index_pair] = true;
			}
		});
		// Reflexivity of free trade
		state.world.for_each_nation([&](auto nid) {
			auto index_pair = nid.index() * state.world.nation_size() + nid.index();
			direct_no_tariffs[index_pair] = true;
		});
		state.world.for_each_nation([&](auto nid) {
			dcon::nation_id sphere = state.world.nation_get_in_sphere_of(nid);
			if(sphere) {
				auto index_pair = nid.index() * state.world.nation_size() + sphere.index();
				direct_no_tariffs[index_pair] = true;
			}
		});
		state.world.for_each_overlord([&](auto ovid) {
			dcon::nation_id subject = state.world.overlord_get_subject(ovid);
			dcon::nation_id overlord = state.world.overlord_get_ruler(ovid);
			if(overlord) {
				auto index_pair = subject.index() * state.world.nation_size() + overlord.index();
				direct_no_tariffs[index_pair] = true;
			}
		});

		state.world.for_each_nation([&](auto A) {
			dcon::nation_id market_leader_A = market_leader.get(A);
			state.world.for_each_nation([&](auto B) {
				dcon::nation_id market_leader_B = market_leader.get(B);

				int32_t base_pair = A.index() * state.world.nation_size() + B.index();

				int32_t indices[3]{
					market_leader_A.index() * int32_t(state.world.nation_size()) + market_leader_B.index(),
					market_leader_A.index() * int32_t(state.world.nation_size()) + B.index(),
					A.index() * int32_t(state.world.nation_size()) + market_leader_B.index(),
				};

				if(market_leader_A && market_leader_B) {
					if(direct_no_tariffs.find(indices[0]) != direct_no_tariffs.end()) {
						no_tariffs[base_pair] = true;
					}
				}
				if(market_leader_A) {
					if(direct_no_tariffs.find(indices[1]) != direct_no_tariffs.end()) {
						no_tariffs[base_pair] = true;
					}
				}
				if(market_leader_B) {
					if(direct_no_tariffs.find(indices[2]) != direct_no_tariffs.end()) {
						no_tariffs[base_pair] = true;
					}
				}
				{
					if(direct_no_tariffs.find(base_pair) != direct_no_tariffs.end()) {
						no_tariffs[base_pair] = true;
					}
				}
			});
		});

		// update cache:

		state.world.for_each_trade_route([&](auto route) {
			auto A = state.world.trade_route_get_origin(route);
			auto B = state.world.trade_route_get_target(route);
			auto s_A = state.world.market_get_zone_from_local_market(A);
			auto s_B = state.world.market_get_zone_from_local_market(B);

			auto capital_A = state.world.state_instance_get_capital(s_A);
			auto capital_B = state.world.state_instance_get_capital(s_B);

			auto controller_A = state.world.province_get_nation_from_province_control(capital_A);
			auto controller_B = state.world.province_get_nation_from_province_control(capital_B);

			auto index = controller_A.index() * state.world.nation_size() + controller_B.index();
			auto index_T = controller_B.index() * state.world.nation_size() + controller_A.index();

			if(trade_closed.find(index) != trade_closed.end()) {
				state.world.trade_route_set_is_trade_forbidden(route, true);
			} else {
				state.world.trade_route_set_is_trade_forbidden(route, false);
			}

			if(no_tariffs.find(index) != no_tariffs.end()) {
				state.world.trade_route_set_is_tariff_applied_origin(route, false);
			} else {
				state.world.trade_route_set_is_tariff_applied_origin(route, true);
			}

			if(no_tariffs.find(index_T) != no_tariffs.end()) {
				state.world.trade_route_set_is_tariff_applied_target(route, false);
			} else {
				state.world.trade_route_set_is_tariff_applied_target(route, true);
			}
		});
	};

	set_profile_point(state, "update trade cache and buffers");

	state.world.execute_serial_over_state_instance([&](auto sids) {
		// US3AC17. if market capital controller is at war with market coastal controller is different
		// or it's actually blockaded
		// consider province blockaded
		// US3AC16

		auto capital = state.world.state_instance_get_capital(sids);
		auto port = coastal_capital_buffer.get(sids);
		auto controller_capital = state.world.province_get_nation_from_province_control(capital);
		auto controller_port = state.world.province_get_nation_from_province_control(port);

		auto occupied = ve::apply([&](auto capital_nation, auto port_nation) {
			return military::are_at_war(state, capital_nation, port_nation);
		}, controller_capital, controller_port);

		state_naval_trade_is_blockaded.set(sids, ve::select(port == dcon::province_id{} || occupied || state.world.province_get_is_blockaded(port), ve::fp_vector{ 1.f }, ve::fp_vector{ 0.f }));
	});

	set_profile_point(state, "blockade_check");

	sanity_check(state);

	/* end initialization parallel block */

	uint32_t total_commodities = state.world.commodity_size();

	/*
		update scoring for provinces
	*/

	static ve::vectorizable_buffer<float, dcon::nation_id> invention_count = ve::vectorizable_buffer<float, dcon::nation_id>(uint32_t(1));
	{
		static uint32_t old_count = 1;
		auto new_count = state.world.nation_size();
		if(new_count > old_count) {
			invention_count = state.world.nation_make_vectorizable_float_buffer();
			old_count = new_count;
		}
	}

	concurrency::parallel_invoke(
		[&]() {
			update_land_ownership(state);
		},
		[&]() {
			update_local_subsistence_factor(state);
		},
		[&]() {
			state.world.execute_serial_over_nation([&](auto nations) {
				invention_count.set(nations, 0.f);
			});
			state.world.for_each_invention([&](auto iid) {
				state.world.execute_serial_over_nation([&](auto nations) {
					auto count =
						invention_count.get(nations)
						+ ve::select(state.world.nation_get_active_inventions(nations, iid), ve::fp_vector(1.0f), ve::fp_vector(0.0f));
					invention_count.set(nations, count);
				});
			});
		}
	);

	// PROFILE
	set_profile_point(state, "land stats and inventions count");

	// store available port capacity ratio per market

	auto port_availability = state.world.market_make_vectorizable_float_buffer();
	auto price_port_capacity = state.world.market_make_vectorizable_float_buffer();
	auto port_total_weight = state.world.market_make_vectorizable_float_buffer();

	province::for_each_market_province_parallel_over_market(state, [&](dcon::market_id mid, dcon::state_instance_id sid, dcon::province_id pid) {
		auto price = state.world.province_get_service_price(pid, services::list::port_capacity);
		auto size = 100.f + state.world.province_get_advanced_province_building_max_private_size(pid, advanced_province_buildings::list::civilian_ports);
		auto local_weight = size / (price_properties::service::epsilon + price);
		port_total_weight.set(mid, port_total_weight.get(mid) + local_weight);
	});
	province::for_each_market_province_parallel_over_market(state, [&](dcon::market_id mid, dcon::state_instance_id sid, dcon::province_id pid) {
		auto price = state.world.province_get_service_price(pid, services::list::port_capacity);
		auto size = 100.f + state.world.province_get_advanced_province_building_max_private_size(pid, advanced_province_buildings::list::civilian_ports);
		auto local_weight = size / (price_properties::service::epsilon + price);
		auto total_weight = port_total_weight.get(mid);
		auto local_demand_ratio = local_weight / total_weight;
		auto sat = state.world.province_get_service_actual_probability_to_buy(pid, services::list::port_capacity);
		port_availability.set(mid, port_availability.get(mid) + local_demand_ratio * sat);
		price_port_capacity.set(mid, price_port_capacity.get(mid) + local_demand_ratio * price);
	});

	// update trade volume based on potential profits right at the start
	// we can't put it between demand and supply generation!
	update_trade_routes_volume(
		state,
		presimulation ? true : false,
		export_tariff_buffer,
		import_tariff_buffer,
		coastal_capital_buffer,
		state_naval_trade_is_blockaded
	);
	dump_trade_probe_trace(state, state.current_date.to_ymd(state.start_date));

	set_profile_point(state, "trade volume");

	sanity_check(state);
	
	state.world.execute_parallel_over_market([&](auto markets) {
		// reset gdp
		state.world.market_set_gdp(markets, 0.f);

		auto states = state.world.market_get_zone_from_local_market(markets);
		auto nations = state.world.state_instance_get_nation_from_state_ownership(states);

		auto invention_factor = invention_count.get(nations) * state.defines.invention_impact_on_demand + 1.0f;

		// STEP 0: gather total demand costs:
		/*
		- Each pop strata and needs type has its own demand modifier, calculated as follows:
		- (national-modifier-to-goods-demand + define:BASE_GOODS_DEMAND) x (national-modifier-to-specific-strata-and-needs-type + 1) x
		(define:INVENTION_IMPACT_ON_DEMAND x number-of-unlocked-inventions + 1, but for non-life-needs only)
		- Each needs demand is also multiplied by  2 - the nation's administrative efficiency if the pop has education / admin /
		military income for that need category
		- We calculate an adjusted pop-size as (0.5 + pop-consciousness / define:PDEF_BASE_CON) x (for non-colonial pops: 1 +
		national-plurality (as a fraction of 100)) x pop-size
		*/

		uint32_t total_commodities = state.world.commodity_size();

		// poor strata update

		{
			uint8_t strata_filter = 0;
			auto offset_life = sys::national_mod_offsets::poor_life_needs;
			auto offset_everyday = sys::national_mod_offsets::poor_everyday_needs;
			auto offset_luxury = sys::national_mod_offsets::poor_luxury_needs;

			auto life_needs_mult =
				(state.world.nation_get_modifier_values(nations, offset_life) + 1.0f)
				* state.defines.alice_lf_needs_scale;
			auto everyday_needs_mult =
				(state.world.nation_get_modifier_values(nations, offset_everyday) + 1.0f)
				* state.defines.alice_ev_needs_scale;
			auto luxury_needs_mult =
				(state.world.nation_get_modifier_values(nations, offset_luxury) + 1.0f)
				* state.defines.alice_lx_needs_scale;

			for(uint32_t i = 1; i < total_commodities; ++i) {
				dcon::commodity_id c{ dcon::commodity_id::value_base_t(i) };

				auto prices = state.world.market_get_price(markets, c);

				auto is_active = state.world.nation_get_unlocked_commodities(nations, c);
				auto life_weights = state.world.market_get_life_needs_weights(markets, c);
				auto everyday_weights = state.world.market_get_everyday_needs_weights(markets, c);
				auto luxury_weights = state.world.market_get_luxury_needs_weights(markets, c);

				state.world.for_each_pop_type([&](dcon::pop_type_id pop_type) {
					if(state.world.pop_type_get_strata(pop_type) != strata_filter) {
						return;
					}

					auto life_base = state.world.pop_type_get_life_needs(pop_type, c) * (needs_scale_enabled ? needs_scale_factor : 1.f);
					auto everyday_base = state.world.pop_type_get_everyday_needs(pop_type, c) * (needs_scale_enabled ? needs_scale_factor : 1.f);
					auto luxury_base = state.world.pop_type_get_luxury_needs(pop_type, c) * (needs_scale_enabled ? needs_scale_factor : 1.f);

					auto life_costs = prices * life_base * life_needs_mult * (needs_share ? ve::fp_vector{ 1.f } : life_weights);
					auto everyday_costs = prices * everyday_base * everyday_needs_mult * everyday_weights * invention_factor;
					auto luxury_costs = prices * luxury_base * luxury_needs_mult * luxury_weights * invention_factor;

					state.world.market_set_life_needs_costs(
						markets,
						pop_type,
						state.world.market_get_life_needs_costs(markets, pop_type) + life_costs
					);
					state.world.market_set_everyday_needs_costs(
						markets,
						pop_type,
						state.world.market_get_everyday_needs_costs(markets, pop_type) + everyday_costs
					);
					state.world.market_set_luxury_needs_costs(
						markets,
						pop_type,
						state.world.market_get_luxury_needs_costs(markets, pop_type) + luxury_costs
					);

#ifndef NDEBUG
					ve::apply(
						[](float x) {
							assert(std::isfinite(x));
						}, state.world.market_get_life_needs_costs(markets, pop_type)
					);
					ve::apply(
						[](float x) {
							assert(std::isfinite(x));
						}, state.world.market_get_everyday_needs_costs(markets, pop_type)
					);
					ve::apply(
						[](float x) {
							assert(std::isfinite(x));
						}, state.world.market_get_luxury_needs_costs(markets, pop_type)
					);
#endif
				});
			}
		}

		// middle strata update

		{
			uint8_t strata_filter = 1;
			auto offset_life = sys::national_mod_offsets::middle_life_needs;
			auto offset_everyday = sys::national_mod_offsets::middle_everyday_needs;
			auto offset_luxury = sys::national_mod_offsets::middle_luxury_needs;

			auto life_needs_mult =
				(state.world.nation_get_modifier_values(nations, offset_life) + 1.0f)
				* state.defines.alice_lf_needs_scale;
			auto everyday_needs_mult =
				(state.world.nation_get_modifier_values(nations, offset_everyday) + 1.0f)
				* state.defines.alice_ev_needs_scale;
			auto luxury_needs_mult =
				(state.world.nation_get_modifier_values(nations, offset_luxury) + 1.0f)
				* state.defines.alice_lx_needs_scale;

			for(uint32_t i = 1; i < total_commodities; ++i) {
				dcon::commodity_id c{ dcon::commodity_id::value_base_t(i) };

				auto prices = state.world.market_get_price(markets, c);

				auto is_active = state.world.nation_get_unlocked_commodities(nations, c);
				auto life_weights = state.world.market_get_life_needs_weights(markets, c);
				auto everyday_weights = state.world.market_get_everyday_needs_weights(markets, c);
				auto luxury_weights = state.world.market_get_luxury_needs_weights(markets, c);

				state.world.for_each_pop_type([&](dcon::pop_type_id pop_type) {
					if(state.world.pop_type_get_strata(pop_type) != strata_filter) {
						return;
					}

					auto life_base = state.world.pop_type_get_life_needs(pop_type, c) * (needs_scale_enabled ? needs_scale_factor : 1.f);
					auto everyday_base = state.world.pop_type_get_everyday_needs(pop_type, c) * (needs_scale_enabled ? needs_scale_factor : 1.f);
					auto luxury_base = state.world.pop_type_get_luxury_needs(pop_type, c) * (needs_scale_enabled ? needs_scale_factor : 1.f);

					auto life_costs = prices * life_base * life_needs_mult * (needs_share ? ve::fp_vector{ 1.f } : life_weights);
					auto everyday_costs = prices * everyday_base * everyday_needs_mult * everyday_weights * invention_factor;
					auto luxury_costs = prices * luxury_base * luxury_needs_mult * luxury_weights * invention_factor;

					state.world.market_set_life_needs_costs(
						markets,
						pop_type,
						state.world.market_get_life_needs_costs(markets, pop_type) + life_costs
					);
					state.world.market_set_everyday_needs_costs(
						markets,
						pop_type,
						state.world.market_get_everyday_needs_costs(markets, pop_type) + everyday_costs
					);
					state.world.market_set_luxury_needs_costs(
						markets,
						pop_type,
						state.world.market_get_luxury_needs_costs(markets, pop_type) + luxury_costs
					);
#ifndef NDEBUG
					ve::apply(
						[](float x) {
							assert(std::isfinite(x));
						}, state.world.market_get_life_needs_costs(markets, pop_type)
							);
					ve::apply(
						[](float x) {
							assert(std::isfinite(x));
						}, state.world.market_get_everyday_needs_costs(markets, pop_type)
							);
					ve::apply(
						[](float x) {
							assert(std::isfinite(x));
						}, state.world.market_get_luxury_needs_costs(markets, pop_type)
							);
#endif
				});
			}
		}

		// rich strata update

		{
			uint8_t strata_filter = 2;
			auto offset_life = sys::national_mod_offsets::rich_life_needs;
			auto offset_everyday = sys::national_mod_offsets::rich_everyday_needs;
			auto offset_luxury = sys::national_mod_offsets::rich_luxury_needs;

			auto life_needs_mult =
				(state.world.nation_get_modifier_values(nations, offset_life) + 1.0f)
				* state.defines.alice_lf_needs_scale;
			auto everyday_needs_mult =
				(state.world.nation_get_modifier_values(nations, offset_everyday) + 1.0f)
				* state.defines.alice_ev_needs_scale;
			auto luxury_needs_mult =
				(state.world.nation_get_modifier_values(nations, offset_luxury) + 1.0f)
				* state.defines.alice_lx_needs_scale;

			for(uint32_t i = 1; i < total_commodities; ++i) {
				dcon::commodity_id c{ dcon::commodity_id::value_base_t(i) };

				auto prices = state.world.market_get_price(markets, c);

				auto is_active = state.world.nation_get_unlocked_commodities(nations, c);
				auto life_weights = state.world.market_get_life_needs_weights(markets, c);
				auto everyday_weights = state.world.market_get_everyday_needs_weights(markets, c);
				auto luxury_weights = state.world.market_get_luxury_needs_weights(markets, c);

				state.world.for_each_pop_type([&](dcon::pop_type_id pop_type) {
					if(state.world.pop_type_get_strata(pop_type) != strata_filter) {
						return;
					}

					auto life_base = state.world.pop_type_get_life_needs(pop_type, c) * (needs_scale_enabled ? needs_scale_factor : 1.f);
					auto everyday_base = state.world.pop_type_get_everyday_needs(pop_type, c) * (needs_scale_enabled ? needs_scale_factor : 1.f);
					auto luxury_base = state.world.pop_type_get_luxury_needs(pop_type, c) * (needs_scale_enabled ? needs_scale_factor : 1.f);

					auto life_costs = prices * life_base * life_needs_mult * (needs_share ? ve::fp_vector{ 1.f } : life_weights);
					auto everyday_costs = prices * everyday_base * everyday_needs_mult * everyday_weights * invention_factor;
					auto luxury_costs = prices * luxury_base * luxury_needs_mult * luxury_weights * invention_factor;

					state.world.market_set_life_needs_costs(
						markets,
						pop_type,
						state.world.market_get_life_needs_costs(markets, pop_type) + life_costs
					);
					state.world.market_set_everyday_needs_costs(
						markets,
						pop_type,
						state.world.market_get_everyday_needs_costs(markets, pop_type) + everyday_costs
					);
					state.world.market_set_luxury_needs_costs(
						markets,
						pop_type,
						state.world.market_get_luxury_needs_costs(markets, pop_type) + luxury_costs
					);

#ifndef NDEBUG
					ve::apply(
						[](float x) {
							assert(std::isfinite(x));
						}, state.world.market_get_life_needs_costs(markets, pop_type)
							);
					ve::apply(
						[](float x) {
							assert(std::isfinite(x));
						}, state.world.market_get_everyday_needs_costs(markets, pop_type)
							);
					ve::apply(
						[](float x) {
							assert(std::isfinite(x));
						}, state.world.market_get_luxury_needs_costs(markets, pop_type)
							);
#endif
				});
			}
		}
	});

	// for new needs (much more elegant...)
	state.world.execute_parallel_over_market([&](auto markets) {
		state.world.for_each_consumption_category([&](auto cat_id) {
			ve::fp_vector total {0.f};
			state.world.for_each_commodity([&](auto c) {
				auto price = state.world.market_get_price(markets, c);
				auto index = c.index() + cat_id.index() * state.world.commodity_size();
				auto consumption_weight = state.world.consumption_category_get_weights(cat_id, c);
				auto w = state.world.market_get_local_consumption_weights(markets, index);
#ifndef NDEBUG
				ve::apply(
					[](float amount) {
							assert(std::isfinite(amount) && amount >= 0.f);
					}, price* consumption_weight* w
				);
#endif
				total = total + price * consumption_weight * w;
			});
#ifndef NDEBUG
			ve::apply(
				[](float amount) {
					assert(std::isfinite(amount) && amount >= 0.f);
				}, total
			);
#endif
			state.world.market_set_cost_per_consumption_category(markets, cat_id, total);
		});
	});

	// PROFILE
	set_profile_point(state, "needs_costs");

	concurrency::parallel_for(0, 5, [&](int32_t index) {
		switch(index) {
		case 0:
			state.world.execute_serial_over_market([&](auto markets) {
				// clear real demand
				state.world.for_each_commodity([&](dcon::commodity_id c) {
					auto old_demand = state.world.market_get_demand(markets, c);
					auto old_aggregated_demand = state.world.market_get_aggregated_demand_history(markets, c);
					if(presimulation) {
						state.world.market_set_aggregated_demand_history(markets, c, old_aggregated_demand * 0.001f + old_demand * 0.999f);
					} else {
						state.world.market_set_aggregated_demand_history(markets, c, old_aggregated_demand * 0.8f + old_demand * 0.2f);
					}

					state.world.market_set_demand(markets, c, ve::fp_vector{});
					state.world.market_set_intermediate_demand(markets, c, ve::fp_vector{});
				});
			});
			break;
		case 1:
			for(int32_t i = 0; i < labor::total; i++) {
				province::ve_for_each_land_province(state, [&](auto ids) {
					state.world.province_set_labor_demand(ids, i, 0.f);
				});
			}
			break;
		case 2:
			services::reset_demand(state);
			break;
		case 3:
			// reset data first:
			state.world.for_each_pop_type([&](auto pt) {
				state.world.execute_serial_over_market([&](auto ids) {
					state.world.market_set_life_needs_scale(ids, pt, 0.f);
					state.world.market_set_everyday_needs_scale(ids, pt, 0.f);
					state.world.market_set_luxury_needs_scale(ids, pt, 0.f);
				});
			});
			state.world.execute_serial_over_market([&](auto ids) {
				state.world.for_each_consumption_category([&](auto cat) {
					state.world.market_set_demand_per_consumption_category(ids, cat, 0.f);
				});
			});
			break;
		case 4:
			state.world.execute_serial_over_market([&](auto ids) {
				state.world.market_set_naval_transportation_demand(ids, 0.f);
				state.world.market_set_land_transportation_demand(ids, 0.f);
				state.world.market_set_total_port_capacity(ids, 0.f);
			});
			break;
		}
	});

	// rgo/factories/artisans consumption
	update_production_consumption(state);

	set_profile_point(state, "production_consumption");

	state.world.for_each_commodity([&](auto cid) {
		bool is_potential_rgo = state.world.commodity_get_rgo_amount(cid) > 0.f;
		bool already_known_to_exist = state.world.commodity_get_actually_exists_in_nature(cid);
		if(is_potential_rgo && !already_known_to_exist) {
			for(auto pid : state.world.in_province) {
				auto potential = state.world.province_get_rgo_size(pid, cid);
				if(potential > 0) {
					state.world.commodity_set_actually_exists_in_nature(cid, true);
					break;
				}
			}
		}
	});

	sanity_check(state);

	// STEP 3 update pops consumption:

	auto potential_ratio_life = state.world.pop_make_vectorizable_float_buffer();
	auto potential_ratio_housing= state.world.pop_make_vectorizable_float_buffer();
	auto potential_ratio_everyday = state.world.pop_make_vectorizable_float_buffer();
	auto potential_ratio_luxury = state.world.pop_make_vectorizable_float_buffer();
	auto potential_ratio_education_public = state.world.pop_make_vectorizable_float_buffer();
	auto potential_ratio_education_private = state.world.pop_make_vectorizable_float_buffer();
	auto demand_life = state.world.pop_make_vectorizable_float_buffer();
	auto demand_housing = state.world.pop_make_vectorizable_float_buffer();
	auto demand_everyday = state.world.pop_make_vectorizable_float_buffer();
	auto demand_luxury = state.world.pop_make_vectorizable_float_buffer();
	auto demand_paid_education = state.world.pop_make_vectorizable_float_buffer();
	std::vector<ve::vectorizable_buffer<float, dcon::pop_id>> demand_consumption_category {};
	state.world.for_each_consumption_category([&](auto cat) {
		demand_consumption_category.emplace_back(ve::vectorizable_buffer<float, dcon::pop_id>(state.world.pop_size()));
	});
	auto satisfaction_from_subsistence = state.world.pop_make_vectorizable_float_buffer();

	update_food_relief(state);

	pops::update_consumption(
		state,
		invention_count,
		potential_ratio_life,
		potential_ratio_housing,
		potential_ratio_everyday,
		potential_ratio_luxury,
		potential_ratio_education_public,
		potential_ratio_education_private,
		demand_life,
		demand_housing,
		demand_everyday,
		demand_luxury,
		demand_paid_education,
		satisfaction_from_subsistence,
		demand_consumption_category
	);

	set_profile_point(state, "pops_consumption");

	sanity_check(state);

	// national income is handled at the end,
	// so we have money stockpile from previous day
	// and can safely use it to calculate spendings and generate demand

	// national spendings ideally should follow the priority:
	// 1) loans interest (otherwise interest gets diluted and can be abused with high admin spending)
	// 2) international treaties (currently it is handled somewhere else, requires investigation)
	// 3) admin spending (can't pay for stuff without taxes)
	// 4) everything else

	// if nation is unable to pay interest it is considered bankrupt
	// money stockpiles after interest are considered BASEBUDGET
	// admin spendings take a ratio of BASEBUDGET to pay for bureaucracy
	// denote them as ADMIN
	// the rest of spending is divided into two groups:
	// 1) LEGACY: these expenses depend on some predefined value
	// 2) RELATIVE: these spendings are equal to ratio of BASEBUDGET
	// if LEGACY and RELATIVE - ADMIN expenses are larger than BASEBUDGET - ADMIN
	// then scale them down

	// AI is considered bankrupt when money stockpiles are lower than 0,
	// which should happen basically never

	// we have to recalculate loan related variables every new round, because they depend on themselves

	static auto spent_on_construction_buffer = ve::vectorizable_buffer<float,dcon::nation_id>(uint32_t(1));
	{
		static uint32_t old_count = 1;
		auto new_count = state.world.nation_size();
		if(new_count > old_count) {
			spent_on_construction_buffer = state.world.nation_make_vectorizable_float_buffer();
			old_count = new_count;
		}
	}
	
	concurrency::combinable<std::vector<dcon::nation_id>> bankrupt_nations;
	state.world.execute_serial_over_nation([&](auto nations) { spent_on_construction_buffer.set(nations, ve::fp_vector{ 0.0f }); });
	nations::parallel_for_each_existing_nation(state, [&](dcon::nation_id n) {

		// handle loans
		bool is_bankrupt = false;
		{
			auto current_money = state.world.nation_get_treasury(n);
			if(state.world.nation_get_is_player_controlled(n)) {
				auto max_loan_amount = max_loan(state, n);
				auto current_loan = state.world.nation_get_local_loan(n);
				auto current_interest = interest_payment(state, n);
				auto required_additional_loan = 0.f;
				auto current_bank_money = state.world.nation_get_national_bank(n);

				if(current_money < current_interest) {
					required_additional_loan = required_additional_loan - current_money;
				}

				if(current_money < current_interest && current_loan + required_additional_loan > max_loan_amount) {
					is_bankrupt = true;
				} else if(current_money > current_interest) {
					// can pay interest without new loans
					state.world.nation_set_treasury(n, current_money - current_interest);
					state.world.nation_set_national_bank(n, current_bank_money + current_interest);
				} else {
					// we have to take additional loan to pay interest and we are able to do it
					state.world.nation_set_local_loan(n, current_loan + required_additional_loan);
					state.world.nation_set_treasury(n, 0);
				}
			} else {
				if(current_money < 0) {
					is_bankrupt = true;
				}
			}
		}

		if(is_bankrupt) {
			bankrupt_nations.local().push_back(n);
		} else {
			float spending_scale = 1.0f;

			// interest is paid and we are not bankrupt,
			// now we can assume that money stockpile is equal to BASE_BUDGET
			auto const treasury_after_interest = state.world.nation_get_treasury(n);
			auto base_budget = treasury_after_interest;
			auto additional_funding = 0.f;
			auto costs = full_spending_cost(state, n, base_budget);
			auto admin = costs.administration;
			auto required_additional_funding = std::max(0.f, costs.total - base_budget);
			auto current_loan = state.world.nation_get_local_loan(n);

			assert(costs.total >= 0.f);

			// if loan is required, then take as much as you can

			if(can_take_loans(state, n)) {
				auto available_loan = std::max(0.f, max_loan(state, n) - current_loan);
				additional_funding = std::min(required_additional_funding, available_loan);
			}

			// by definition, ADMIN must be lower or equal than BASE_BUDGET, so we can always pay for admin budget

			if(base_budget + additional_funding >= costs.total) {
				spending_scale = 1.f;
			} else {
				spending_scale =
					(costs.total - admin < 0.001f)
					? 1.f
					: (base_budget + additional_funding - admin) / (costs.total - admin);
			}

			assert(spending_scale >= 0);
			assert(std::isfinite(spending_scale));

			// spend money
			auto const budget_debit = std::min(base_budget, (costs.total - admin) * spending_scale + admin);
			state.world.nation_set_treasury(n, base_budget - budget_debit);
			state.world.nation_set_spending_level(n, spending_scale);
			state.world.nation_set_last_base_budget(n, base_budget);
			if(gov_purchase_settlement && !is_presimulation_update()) {
				if(gov_purchase_escrow.size() <= size_t(n.index()))
					gov_purchase_escrow.resize(size_t(n.index()) + 1, 0.0);
				auto const goods_cost = costs.army + costs.navy + costs.construction + costs.stockpile;
				auto const goods_after_admin = std::max(0.f, budget_debit - admin);
				auto const goods_budget = std::min(goods_cost * spending_scale, goods_after_admin);
					if(std::isfinite(goods_budget)) {
						gov_purchase_escrow[size_t(n.index())] = double(goods_budget);
						if(gov_cash_trace_active() && size_t(n.index()) < gov_budget_day.size())
							gov_budget_day[size_t(n.index())].gov_purchase_reserved = double(goods_budget);
					}
			}

			

			if (additional_funding > 0.f) {
				// take the loan
				state.world.nation_set_local_loan(n, current_loan + additional_funding);
				state.world.nation_set_treasury(n, 0);
			} else {
				// repay the loan
				auto money_before = state.world.nation_get_treasury(n);
				auto paid_loan = std::min(money_before, current_loan);
				auto remaining_loan_after = std::max(0.f, current_loan - paid_loan);
				auto money_after = std::max(0.f, money_before - paid_loan);

				state.world.nation_set_local_loan(n, remaining_loan_after);
				state.world.nation_set_treasury(n, money_after);
				// we do not increase national bank
				// because it stores the sum of loaned money and money available for a loan
			}
			trace_gov_budget_snapshot(
				state, n, base_budget, costs, spending_scale, required_additional_funding,
				additional_funding, treasury_after_interest, base_budget - budget_debit,
				state.world.nation_get_treasury(n));

			spent_on_construction_buffer.set(n, spending_scale * costs.construction);

			// use calculated values to perform actual consumption

			auto total_tokens = state.world.nation_get_subsidy_token_total(n);
			auto total_token_budget = base_budget * spending_scale * float(state.world.nation_get_subsidies_spending(n)) / 100.f;
			auto token_price = total_tokens == 0.f ? 0.f : total_token_budget / (total_tokens + economy::numerical::commodity_unit::epsilon);
			assert(std::isfinite(token_price));
			state.world.nation_set_subsidy_token_price(n, token_price);
			update_national_consumption(state, n, spending_scale, base_budget);
			update_consumption_administration(state, n, base_budget);
		}
	
	});


	// private budget. Must be run in a seperate loop as it iterates over nation owned states, whereas the prev national consumption loop iterates over nation controlled states
	nations::parallel_for_each_existing_nation(state, [&](dcon::nation_id n) {
		float private_spending_scale = 1.0f;
		float pi_total = full_private_investment_cost(state, n);
		float perceived_spending = pi_total;
		float pi_budget = state.world.nation_get_private_investment(n) * investment_pool_investment_per_day;
		// LOCAL FIX (not upstream): guard the ratio against a zero or slightly negative pool.
		// Upstream divides by pi_total whenever it exceeds a negative budget, which yields -inf
		// when pi_total == 0 and the investment pool has drifted a hair below zero; that -inf then
		// poisons private construction demand and every downstream money aggregate with NaN.
		// Semantics are unchanged whenever pi_total > 0: scale = min(1, budget / spend), >= 0.
		if(perceived_spending <= 0.f) {
			private_spending_scale = 1.f;
		} else if(perceived_spending <= pi_budget) {
			private_spending_scale = 1.f;
		} else {
			private_spending_scale = std::max(0.f, pi_budget) / perceived_spending;
		}
		assert(std::isfinite(private_spending_scale) && private_spending_scale >= 0.f && private_spending_scale <= 1.f);
		state.world.nation_set_private_investment_effective_fraction(n, private_spending_scale);
		state.world.nation_set_private_investment(
			n,
			std::max(0.0f, state.world.nation_get_private_investment(n) - pi_total * private_spending_scale)
		);

		update_private_consumption(state, n, private_spending_scale);
	});

	{
		auto total_vector = bankrupt_nations.combine([](auto& a, auto& b) {
			std::vector<dcon::nation_id> result(a.begin(), a.end());
			result.insert(result.end(), b.begin(), b.end());
			return result;
		});
		std::sort(total_vector.begin(), total_vector.end(), [](auto a, auto b) { return a.value < b.value; });
		for(auto& n : total_vector) {		
			go_bankrupt(state, n);
			state.world.nation_set_spending_level(n, 0.f);
			state.world.nation_set_last_base_budget(n, 0.f);
			update_national_consumption(state, n, 0.f, 0.f);
			update_consumption_administration(state, n, 0.f);
		}
	}

	sanity_check(state);

	set_profile_point(state, "national_consumption");

	concurrency::parallel_invoke(
		[&]() {
			advanced_province_buildings::update_national_size(state);
		},
		[&]() {
			advanced_province_buildings::update_private_size(state);
		}
	);

	advanced_province_buildings::update_consumption(state);

	set_profile_point(state, "apb_consumption");

	sanity_check(state);

	update_trade_routes_consumption(state);

	set_profile_point(state, "routes_consumption");

	province::for_each_market_province_parallel_over_market(state, [&](dcon::market_id mid, dcon::state_instance_id sid, dcon::province_id pid) {
		auto local_price = state.world.province_get_service_price(pid, services::list::port_capacity);
		auto local_size = state.world.province_get_advanced_province_building_max_private_size(pid, advanced_province_buildings::list::civilian_ports);
		auto local_weight = local_size / (price_properties::service::epsilon + local_price);
		auto current_weight = state.world.market_get_total_port_capacity_weight(mid);
		state.world.market_set_total_port_capacity_weight(mid, current_weight + local_weight);
		auto current_size = state.world.market_get_total_port_capacity(mid);
		state.world.market_set_total_port_capacity(mid, current_size + local_size);
	});
	province::for_each_market_province_parallel_over_market(state, [&](dcon::market_id mid, dcon::state_instance_id sid, dcon::province_id pid) {
		auto local_price = state.world.province_get_service_price(pid, services::list::port_capacity);
		auto local_size = state.world.province_get_advanced_province_building_max_private_size(pid, advanced_province_buildings::list::civilian_ports);
		auto local_weight = local_size / (price_properties::service::epsilon + local_price);
		auto current_weight = state.world.market_get_total_port_capacity_weight(mid);
		state.world.market_set_weighted_port_price_cost(mid, current_weight == 0.f ? 0.f : local_price * local_weight / current_weight);
	});

	auto const trace_ymd = state.current_date.to_ymd(state.start_date);
	if(trace_market_flow && market_flow_snap.size() < size_t(state.world.market_size()))
		market_flow_snap.assign(size_t(state.world.market_size()), market_flow_snapshot{});
	if(trace_econ_closure && econ_market_day.size() < size_t(state.world.market_size()))
		econ_market_day.assign(size_t(state.world.market_size()), market_flow_snapshot{});
	dump_market_flow_trace(state, trace_ymd);
	dump_buyer_ledger_trace(state, trace_ymd);
	dump_grain_trace(state, trace_ymd);
	dump_grain_flow_trace(state, trace_ymd);
	dump_needs_calib_trace(state, trace_ymd);
	dump_joint_clear_probe(state, trace_ymd);
	dump_price_decomp_trace(state, trace_ymd);
	dump_pop_demand_probe(state, trace_ymd);
	dump_rgo_subsistence_trace(state, trace_ymd);
	dump_labor_reservation_trace(state, trace_ymd);

	if(seller_payout || household_clearing) {
		auto const today = state.current_date.to_ymd(state.start_date);
		auto const key = int(today.year) * 12 + int(today.month);
		if(key != seller_share_cache_key)
			rebuild_seller_share_cache(state, key);
	}
	state.world.execute_parallel_over_market([&](auto market){
		auto area = state.world.market_get_zone_from_local_market(market);
		auto nation = state.world.state_instance_get_nation_from_state_ownership(area);
		auto const trade_escrow_active = trade_escrow_enabled();

		auto budget = state.world.market_get_stockpile(market, economy::money);
		auto const money_before = budget;

		auto const trade_arbitrage = state.world.market_get_arbitrage(market);
		auto arbitrage = trade_escrow_active ? ve::fp_vector{ 0.f } : trade_arbitrage;
		auto investments = state.world.market_get_pop_investments(market);
		state.world.market_set_pop_investments(market, 0.f);
		auto unused_dividends = state.world.market_get_pop_dividends(market);
		auto sales = state.world.market_get_sales(market);
		state.world.market_set_sales(market, 0.f);
		auto purchases = state.world.market_get_purchases(market);
		if(market_cash)
			purchases = ve::min(purchases, ve::max(0.f, budget));
		auto const trade_export_gains = state.world.market_get_export_cut(market);
		auto const trade_import_spent = state.world.market_get_import_spending(market);
		auto export_gains = trade_escrow_active ? ve::fp_vector{ 0.f } : trade_export_gains;
		auto import_spent = trade_escrow_active ? ve::fp_vector{ 0.f } : trade_import_spent;

		auto reinvestment = ve::max(0.f, budget * 0.05f);
		auto debt_payment = ve::max(0.f, -budget * 0.5f);
		budget = budget - reinvestment + debt_payment;


		auto const buyer_payment = economy::pops::buyer_escrow_enabled()
			? ve::apply([](dcon::market_id m) { return economy::pops::market_consumption_spending(m); }, market)
			: ve::fp_vector{ 0.f };
		auto const market_receipts = household_clearing
			? ve::fp_vector{ 0.f }
			: (economy::pops::buyer_escrow_enabled() ? buyer_payment : sales);
		auto earn = ve::select(arbitrage > 0.f, arbitrage, 0.f) + export_gains + investments + unused_dividends
			+ market_receipts + reinvestment;
		auto const earn_before_repayment = earn;
		auto const credit_repayment = trade_escrow_active
			? ve::apply([&](dcon::market_id m, float income) {
				return float(trade_repay_credit(state, m, double(std::max(0.f, income))));
			}, market, earn - reinvestment)
			: ve::fp_vector{ 0.f };
		earn = earn - credit_repayment;

		auto next_dividends = earn * economy::pops::trade_dividends_rate;
		state.world.market_set_pop_dividends(market, next_dividends);
		state.world.market_set_last_pop_dividends(market, next_dividends);


		//auto total_spend = state.world.market_get_total_spend(market);

		auto supposed_construction_spending = 0.f;
		auto shipping_satisfaction = state.world.market_get_naval_transportation_demand_satisfaction(market);
		auto ship_building_spend = earn * ve::min(0.1f, (1.f - shipping_satisfaction));

		auto total_shipbuilding_costs = ve::fp_vector{ 0.f };

		auto current_size = state.world.market_get_total_port_capacity(market);
		auto ship_building_speed = current_size / 10000.f;		

		/*
		Ships scoring:
		Proportional to speed * hull / cost.
		*/
		ve::fp_vector total_score = 0.f;
		for(uint32_t u = 0; u < state.military_definitions.unit_base_definitions.size(); ++u) {
			dcon::unit_type_id uid = dcon::unit_type_id{ dcon::unit_type_id::value_base_t(u) };
			military::unit_definition& def = state.military_definitions.unit_base_definitions[uid];
			if (def.is_land) continue;
			if (def.type != military::unit_type::transport) continue;
			auto researched = ve::select(def.active || state.world.nation_get_active_unit(nation, uid), ve::fp_vector{ 1.f }, ve::fp_vector{ 0.f });
			ve::fp_vector ship_cost = 0.f;
			auto& costs = def.build_cost;
			for(uint8_t i = 0; i < costs.set_size; i++) {
				auto cid = costs.commodity_type[i];
				if(!cid) break;
				auto amount = costs.commodity_amounts[i];
				ship_cost = ship_cost + state.world.market_get_price(market, cid) * amount;
			}
			auto speed = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).maximum_speed;}, nation);
			auto hull = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).defence_or_hull;}, nation);
			auto score = researched * speed * hull / (price_properties::commodity::min + ship_cost);
			total_score = total_score + score;
		}

		ve::fp_vector total_abstract_cargo_potential{ 0.f };
		ve::fp_vector total_maintenance_costs{ 0.f };
		ve::fp_vector total_port_services_required{ 0.f };

		for(uint32_t u = 0; u < state.military_definitions.unit_base_definitions.size(); ++u) {
			dcon::unit_type_id uid = dcon::unit_type_id{ dcon::unit_type_id::value_base_t(u) };
			military::unit_definition& def = state.military_definitions.unit_base_definitions[uid];
			if(def.is_land) continue;
			if(def.type != military::unit_type::transport) continue;
			auto researched = ve::select(def.active || state.world.nation_get_active_unit(nation, uid), ve::fp_vector{ 1.f }, ve::fp_vector{ 0.f });
			ve::fp_vector ship_cost = 0.f;
			auto& costs = def.build_cost;
			for(uint8_t i = 0; i < costs.set_size; i++) {
				auto cid = costs.commodity_type[i];
				if(!cid) break;
				auto amount = costs.commodity_amounts[i];
				ship_cost = ship_cost + state.world.market_get_price(market, cid) * amount;
			}

			auto speed = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).maximum_speed;}, nation);
			auto hull = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).defence_or_hull;}, nation);
			auto cargo_abstract_per_day = researched * speed * hull;

			auto score = cargo_abstract_per_day / (price_properties::commodity::min + ship_cost);
			auto weight = ve::select(total_score == 0.f, 0.f, score / total_score);

			auto maintenance_per_ship = vic2_ship_crew_size * state.world.market_get_port_services_weighted_price(market);
			auto& supply_cost = def.supply_cost;
			for(uint8_t i = 0; i < supply_cost.set_size; i++) {
				auto cid = supply_cost.commodity_type[i];
				if(!cid) break;
				auto amount = supply_cost.commodity_amounts[i] * cargo_ship_maintenance_reduction;
				maintenance_per_ship = maintenance_per_ship + state.world.market_get_price(market, cid) * amount;
			}
			auto existing_count = state.world.market_get_owned_ships(market, uid);
			auto estimated_maintenance_cost = maintenance_per_ship * existing_count;

			total_port_services_required = existing_count + vic2_ship_crew_size * existing_count;

			total_maintenance_costs = total_maintenance_costs + estimated_maintenance_cost;
			total_abstract_cargo_potential = total_abstract_cargo_potential + cargo_abstract_per_day;

			total_shipbuilding_costs = total_shipbuilding_costs + ship_building_speed * weight * ship_cost;
		}

		ship_building_spend = ve::min(ship_building_spend, total_shipbuilding_costs);
		auto ship_maintenance_spend = ve::min(total_maintenance_costs, earn * 0.1f);
		
		auto maintenance_costs_per_abstract_unit_of_cargo = ve::select(total_abstract_cargo_potential == 0.f, 0.f, total_maintenance_costs / (total_abstract_cargo_potential));
		state.world.market_set_naval_transportation_price(market, maintenance_costs_per_abstract_unit_of_cargo / vic2_hull_to_tonn / vic2_knots_to_km_per_day);

		auto spend = ve::select(arbitrage > 0.f, 0.f, -arbitrage) + import_spent + purchases + next_dividends + debt_payment + ship_building_spend + ship_maintenance_spend;

		auto spend_on_ships_maintenance_ratio = ve::select(total_maintenance_costs == 0.f, 0.f, ship_maintenance_spend / total_maintenance_costs);
		auto spend_on_ships_ratio = ve::select(total_shipbuilding_costs == 0.f, 0.f, ship_building_spend / total_shipbuilding_costs);

		state.world.market_set_land_transportation_price(market, 0.f);
		state.world.market_set_naval_transportation_demand_satisfaction(market, 1.f);
		state.world.market_set_land_transportation_demand_satisfaction(market, 1.f);

		state.world.market_set_port_services_demand(market, 0.f);

		auto const trade_earn = earn_before_repayment + trade_export_gains
			+ ve::select(trade_arbitrage > 0.f, trade_arbitrage, ve::fp_vector{ 0.f });
		auto const trade_spend = spend + trade_import_spent
			+ ve::select(trade_arbitrage > 0.f, ve::fp_vector{ 0.f }, -trade_arbitrage);
		auto spending_ability_ratio = ve::min(1.f, ve::max(0.f, ve::select(trade_spend == 0.f, 1.f, trade_earn / trade_spend)));
		// We don't want to spend a lot more than we earn on imports
		auto import_ratio = ve::min(1.f, ve::max(0.f, ve::select(trade_earn == 0.f, 1.f, trade_import_spent / trade_earn)));

		state.world.market_set_trade_house_budget_scale(market, spending_ability_ratio);
		state.world.market_set_trade_house_budget_import_scale(market, import_ratio);

		auto refund = state.world.market_get_shipbuilding_refund(market);

		auto const next_money = budget + refund + earn - spend;
		state.world.market_set_stockpile(market, economy::money, next_money);

		if(seller_payout && !household_clearing) {
			auto const payout_base = seller_payout_buyer_base ? buyer_payment : sales;
			ve::apply([&](dcon::market_id m, float sold) {
				if(!std::isfinite(sold) || !(sold > 0.f))
					return;
				if(size_t(m.index()) >= seller_share_cache.size())
					return;
				auto const& entry = seller_share_cache[size_t(m.index())];
				if(!(entry.total > 0.f) || !std::isfinite(entry.total))
					return;
				auto const money = state.world.market_get_stockpile(m, economy::money);
				if(!std::isfinite(money))
					return;
				// cash-in-advance: the market can only pay out what it holds; the clearing loop
				// allows a bounded overdraft so producers are paid the full sales value
				auto const pay = clearing_loop
					? std::min(sold, std::max(0.f, money) + clearing_credit_limit)
					: std::min(sold, std::max(0.f, money));
				if(!(pay > 0.f))
					return;
				state.world.market_set_stockpile(m, economy::money, money - pay);
				if(trace_market_flow && size_t(m.index()) < market_flow_snap.size())
					market_flow_snap[size_t(m.index())].payout += pay;
				for(auto const& ps : entry.provinces) {
					auto const own = ps.rgo + ps.guild + ps.factory;
					if(!(own > 0.f) || !std::isfinite(own))
						continue;
					auto const amount = pay * own / entry.total;
					if(!std::isfinite(amount))
						continue;
					if(ps.rgo > 0.f)
						state.world.province_set_rgo_bank(ps.province, state.world.province_get_rgo_bank(ps.province) + amount * ps.rgo / own);
					if(ps.guild > 0.f)
						state.world.province_set_artisan_bank(ps.province, state.world.province_get_artisan_bank(ps.province) + amount * ps.guild / own);
					if(ps.factory > 0.f)
						state.world.province_set_factory_bank(ps.province, state.world.province_get_factory_bank(ps.province) + amount * ps.factory / own);
				}
			}, market, payout_base);
		}
		if(gov_stockpile_purchase) {
			ve::apply([&](dcon::market_id m) {
				if(size_t(m.index()) >= seller_share_cache.size())
					return;
				auto const& entry = seller_share_cache[size_t(m.index())];
				if(!(entry.total > 0.f) || !std::isfinite(entry.total))
					return;
				auto const sid = state.world.market_get_zone_from_local_market(m);
				auto const n = state.world.state_instance_get_nation_from_state_ownership(sid);
				if(!n)
					return;
				auto const bank = state.world.nation_get_national_bank(n);
				if(!std::isfinite(bank))
					return;
				float total_credit = 0.f;
				for(uint32_t ci = 1; ci < state.world.commodity_size(); ++ci) {
					dcon::commodity_id c{ dcon::commodity_id::value_base_t(ci) };
					if(c == economy::money)
						continue;
					auto const stock = state.world.market_get_stockpile(m, c);
					auto const current_demand = state.world.market_get_demand(m, c);
					auto const target = current_demand * gov_stockpile_target_days;
					auto const excess = std::max(0.f, stock - target);
					if(!(excess > 0.f) || !std::isfinite(excess))
						continue;
					auto const price = state.world.market_get_price(m, c);
					if(!(price > 0.f) || !std::isfinite(price))
						continue;
					auto const available = std::max(0.f, bank - total_credit);
					auto const credit = std::min(excess * price, available);
					if(!(credit > 0.f) || !std::isfinite(credit))
						continue;
					auto const qty = credit / price;
					state.world.market_set_stockpile(m, c, stock - qty);
					state.world.nation_set_total_stockpiles(n, c, state.world.nation_get_total_stockpiles(n, c) + qty);
					total_credit += credit;
				}
				if(!(total_credit > 0.f) || !std::isfinite(total_credit))
					return;
				state.world.nation_set_national_bank(n, bank - total_credit);
				for(auto const& ps : entry.provinces) {
					auto const own = ps.rgo + ps.guild + ps.factory;
					if(!(own > 0.f) || !std::isfinite(own))
						continue;
					auto const amount = total_credit * own / entry.total;
					if(!std::isfinite(amount))
						continue;
					if(ps.rgo > 0.f)
						state.world.province_set_rgo_bank(ps.province, state.world.province_get_rgo_bank(ps.province) + amount * ps.rgo / own);
					if(ps.guild > 0.f)
						state.world.province_set_artisan_bank(ps.province, state.world.province_get_artisan_bank(ps.province) + amount * ps.guild / own);
					if(ps.factory > 0.f)
						state.world.province_set_factory_bank(ps.province, state.world.province_get_factory_bank(ps.province) + amount * ps.factory / own);
				}
			}, market);
		}
		if(false) {
			ve::apply([&](dcon::market_id m, float sold) {
				if(size_t(m.index()) >= seller_share_cache.size())
					return;
				auto const& entry = seller_share_cache[size_t(m.index())];
				if(!(entry.total > 0.f) || !std::isfinite(entry.total))
					return;
				// LOCAL EXPERIMENT: value the physical surplus at cost, not at the collapsed
				// market price; national accounts value inventory at cost.
				float inventory = 0.f;
				for(uint32_t ci = 1; ci < state.world.commodity_size(); ++ci) {
					dcon::commodity_id c{ dcon::commodity_id::value_base_t(ci) };
					if(c == economy::money)
						continue;
					auto const s_avail = state.world.market_get_supply(m, c);
					auto const d_emand = state.world.market_get_demand(m, c);
					auto const unsold = std::max(0.f, s_avail - d_emand);
					if(unsold > 0.f && std::isfinite(unsold))
						inventory += unsold * state.world.commodity_get_cost(c);
				}
				if(!(inventory > 0.f) || !std::isfinite(inventory))
					return;
				auto const sid = state.world.market_get_zone_from_local_market(m);
				auto const n = state.world.state_instance_get_nation_from_state_ownership(sid);
				if(!n)
					return;
				auto const bank = state.world.nation_get_national_bank(n);
				if(!std::isfinite(bank))
					return;
				// cash-limited inventory investment: the bank can only lend what it holds
				auto const credit = std::min(inventory, std::max(0.f, bank));
				if(!(credit > 0.f) || !std::isfinite(credit))
					return;
				state.world.nation_set_national_bank(n, bank - credit);
				for(auto const& ps : entry.provinces) {
					auto const own = ps.rgo + ps.guild + ps.factory;
					if(!(own > 0.f) || !std::isfinite(own))
						continue;
					auto const amount = credit * own / entry.total;
					if(!std::isfinite(amount))
						continue;
					if(ps.rgo > 0.f)
						state.world.province_set_rgo_bank(ps.province, state.world.province_get_rgo_bank(ps.province) + amount * ps.rgo / own);
					if(ps.guild > 0.f)
						state.world.province_set_artisan_bank(ps.province, state.world.province_get_artisan_bank(ps.province) + amount * ps.guild / own);
					if(ps.factory > 0.f)
						state.world.province_set_factory_bank(ps.province, state.world.province_get_factory_bank(ps.province) + amount * ps.factory / own);
				}
			}, market, sales);
		}

		if(trace_market_flow || trace_econ_closure) {
			auto add_flow = [&](float market_flow_snapshot::*field, auto vec) {
				ve::apply([&](dcon::market_id m, float v) {
					if(trace_market_flow && size_t(m.index()) < market_flow_snap.size())
						market_flow_snap[size_t(m.index())].*field += v;
					if(trace_econ_closure && size_t(m.index()) < econ_market_day.size())
						econ_market_day[size_t(m.index())].*field += v;
				}, market, vec);
			};
			add_flow(&market_flow_snapshot::money_before, money_before);
			add_flow(&market_flow_snapshot::money_after, next_money);
			add_flow(&market_flow_snapshot::sales, sales);
			add_flow(&market_flow_snapshot::buyer_payment, buyer_payment);
			add_flow(&market_flow_snapshot::purchases, purchases);
			add_flow(&market_flow_snapshot::exports, export_gains);
			add_flow(&market_flow_snapshot::imports, import_spent);
			add_flow(&market_flow_snapshot::investments, investments);
			add_flow(&market_flow_snapshot::unused_dividends, unused_dividends);
			add_flow(&market_flow_snapshot::dividends, next_dividends);
			add_flow(&market_flow_snapshot::reinvest, reinvestment);
			add_flow(&market_flow_snapshot::debt, debt_payment);
			add_flow(&market_flow_snapshot::ship_build, ship_building_spend);
			add_flow(&market_flow_snapshot::ship_maint, ship_maintenance_spend);
			add_flow(&market_flow_snapshot::refund, refund);
			add_flow(&market_flow_snapshot::arb_pos, ve::select(arbitrage > 0.f, arbitrage, 0.f));
			add_flow(&market_flow_snapshot::arb_neg, ve::select(arbitrage > 0.f, 0.f, -arbitrage));
		}

		state.world.market_set_total_earn(market, trade_earn);
		state.world.market_set_total_paid(market, trade_spend);

		state.world.market_set_shipbuilding_spending_ratio(market, spend_on_ships_ratio);
		state.world.market_set_ships_maintenance_spending_ratio(market, spend_on_ships_maintenance_ratio);

		// register shipbuilding demand
		for(uint32_t u = 0; u < state.military_definitions.unit_base_definitions.size(); ++u) {
			dcon::unit_type_id uid = dcon::unit_type_id{ dcon::unit_type_id::value_base_t(u) };
			military::unit_definition& def = state.military_definitions.unit_base_definitions[uid];
			if(def.is_land) continue;
			if(def.type != military::unit_type::transport) continue;
			auto researched = ve::select(def.active || state.world.nation_get_active_unit(nation, uid), ve::fp_vector{ 1.f }, ve::fp_vector{ 0.f });
			ve::fp_vector ship_cost = 0.f;
			auto& costs = def.build_cost;
			for(uint8_t i = 0; i < costs.set_size; i++) {
				auto cid = costs.commodity_type[i];
				if(!cid) break;
				auto amount = costs.commodity_amounts[i];
				ship_cost = ship_cost + state.world.market_get_price(market, cid) * amount;
			}
			auto speed = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).maximum_speed; }, nation);
			auto hull = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).defence_or_hull; }, nation);
			auto score = researched * speed * hull / (price_properties::commodity::min + ship_cost);
			auto weight = ve::select(total_score == 0.f, 0.f, score / total_score);
			for(uint8_t i = 0; i < costs.set_size; i++) {
				auto cid = costs.commodity_type[i];
				if(!cid) break;
				auto amount = costs.commodity_amounts[i];
				auto demanded_amount = ship_building_speed * amount * weight * spend_on_ships_ratio;
				register_demand(state, market, cid, demanded_amount);
			}

			auto existing_count = state.world.market_get_owned_ships(market, uid);
			auto& supply_cost = def.supply_cost;
			for(uint8_t i = 0; i < supply_cost.set_size; i++) {
				auto cid = supply_cost.commodity_type[i];
				if(!cid) break;
				auto amount = supply_cost.commodity_amounts[i] * cargo_ship_maintenance_reduction;
				auto demanded_amount = existing_count * amount * spend_on_ships_maintenance_ratio;
				register_demand(state, market, cid, demanded_amount);
			}

			auto old_port_demand = state.world.market_get_port_services_demand(market);
			auto demanded_port_services = existing_count * vic2_ship_crew_size;
			state.world.market_set_port_services_demand(market, old_port_demand + demanded_port_services);
		}
	});

	if(inventory_finance) {
		state.world.for_each_market([&](dcon::market_id m) {
			if(size_t(m.index()) >= seller_share_cache.size())
				return;
			auto const& entry = seller_share_cache[size_t(m.index())];
			if(!(entry.total > 0.f) || !std::isfinite(entry.total))
				return;
			auto const sid = state.world.market_get_zone_from_local_market(m);
			auto const n = state.world.state_instance_get_nation_from_state_ownership(sid);
			if(!n)
				return;
			auto bank = state.world.nation_get_national_bank(n);
			if(!std::isfinite(bank))
				return;
			if(bank < 0.f) {
				double producer_total = 0.0;
				for(auto const& ps : entry.provinces) {
					auto const own = ps.rgo + ps.guild + ps.factory;
					if(!(own > 0.f))
						continue;
					if(ps.rgo > 0.f) producer_total += double(std::max(0.f, state.world.province_get_rgo_bank(ps.province)));
					if(ps.guild > 0.f) producer_total += double(std::max(0.f, state.world.province_get_artisan_bank(ps.province)));
					if(ps.factory > 0.f) producer_total += double(std::max(0.f, state.world.province_get_factory_bank(ps.province)));
				}
				// sales-first working capital: repay the outstanding CB credit from the
				// market's producer balances before issuing new inventory credit.
				auto const repay = std::min(double(-bank), producer_total * 0.8);
				if(repay > 0.0 && std::isfinite(repay)) {
					for(auto const& ps : entry.provinces) {
						auto const own = ps.rgo + ps.guild + ps.factory;
						if(!(own > 0.f))
							continue;
						auto const amount = float(repay) * own / entry.total;
						if(!std::isfinite(amount))
							continue;
						if(ps.rgo > 0.f) state.world.province_set_rgo_bank(ps.province, std::max(0.f, state.world.province_get_rgo_bank(ps.province) - amount * ps.rgo / own));
						if(ps.guild > 0.f) state.world.province_set_artisan_bank(ps.province, std::max(0.f, state.world.province_get_artisan_bank(ps.province) - amount * ps.guild / own));
						if(ps.factory > 0.f) state.world.province_set_factory_bank(ps.province, std::max(0.f, state.world.province_get_factory_bank(ps.province) - amount * ps.factory / own));
					}
					bank += float(repay);
					state.world.nation_set_national_bank(n, bank);
				}
			}
			double inventory = 0.0;
			for(uint32_t ci = 1; ci < state.world.commodity_size(); ++ci) {
				dcon::commodity_id c{ dcon::commodity_id::value_base_t(ci) };
				if(c == economy::money)
					continue;
				auto const sup = state.world.market_get_supply(m, c);
				auto const offer = state.world.market_get_stockpile_sales(m, c);
				auto const dem = state.world.market_get_demand(m, c);
				// LOCAL EXPERIMENT: finance current production only, not the merchant
				// stockpile offer that is already part of market supply.
				auto const production = std::max(0.f, sup - offer);
				auto const unsold = std::max(0.f, production - dem);
				if(unsold > 0.f && std::isfinite(unsold))
					inventory += double(unsold) * double(state.world.commodity_get_cost(c));
			}
			if(!(inventory > 0.0) || !std::isfinite(inventory))
				return;
			auto const available = std::max(0.f, bank + cb_credit_limit);
			auto const credit = std::min(float(inventory), available);
			if(!(credit > 0.f) || !std::isfinite(credit))
				return;
			state.world.nation_set_national_bank(n, bank - credit);
			for(auto const& ps : entry.provinces) {
				auto const own = ps.rgo + ps.guild + ps.factory;
				if(!(own > 0.f) || !std::isfinite(own))
					continue;
				auto const amount = credit * own / entry.total;
				if(!std::isfinite(amount))
					continue;
				if(ps.rgo > 0.f) state.world.province_set_rgo_bank(ps.province, state.world.province_get_rgo_bank(ps.province) + amount * ps.rgo / own);
				if(ps.guild > 0.f) state.world.province_set_artisan_bank(ps.province, state.world.province_get_artisan_bank(ps.province) + amount * ps.guild / own);
				if(ps.factory > 0.f) state.world.province_set_factory_bank(ps.province, state.world.province_get_factory_bank(ps.province) + amount * ps.factory / own);
			}
		});
	}

	if(gov_stockpile_purchase)
		recreate_total_government_stockpiles(state);

	if(closed_settlement) {
		state.world.for_each_market([&](dcon::market_id m) {
			auto const sid = state.world.market_get_zone_from_local_market(m);
			auto const n = state.world.state_instance_get_nation_from_state_ownership(sid);
			if(!n)
				return;
			auto const earn = state.world.market_get_total_earn(m);
			auto const spend = state.world.market_get_total_paid(m);
			auto const export_gains = state.world.market_get_export_cut(m);
			auto const import_spent = state.world.market_get_import_spending(m);
			auto const refund = state.world.market_get_shipbuilding_refund(m);
			if(!std::isfinite(earn) || !std::isfinite(spend) || !std::isfinite(export_gains)
				|| !std::isfinite(import_spent) || !std::isfinite(refund))
				return;
			auto const trade_net = export_gains - import_spent;
			auto const market_delta = earn - spend + refund;
			auto const domestic_net = market_delta - trade_net;
			auto const bank = state.world.nation_get_national_bank(n);
			if(!std::isfinite(trade_net) || !std::isfinite(domestic_net) || !std::isfinite(bank))
				return;
			auto const new_bank = bank - domestic_net;
			if(!std::isfinite(new_bank) || std::abs(new_bank) > 1e15f || std::abs(domestic_net) > 1e15f)
				return;
			state.world.nation_set_national_bank(n, new_bank);
			if(foreign_settlement.size() <= size_t(n.index()))
				foreign_settlement.resize(size_t(n.index()) + 1, 0.f);
			auto const new_foreign = foreign_settlement[n.index()] - trade_net;
			if(std::isfinite(new_foreign))
				foreign_settlement[n.index()] = new_foreign;
		});
	}

	if(producer_settlement) {
		state.world.for_each_market([&](dcon::market_id m) {
			auto const sid = state.world.market_get_zone_from_local_market(m);
			auto const n = state.world.state_instance_get_nation_from_state_ownership(sid);
			if(!n)
				return;
			auto const purchases = state.world.market_get_purchases(m);
			state.world.market_set_purchases(m, 0.f);
			if(!std::isfinite(purchases) || !(purchases > 0.f))
				return;
			auto const bank = state.world.nation_get_national_bank(n);
			auto const new_bank = bank + purchases;
			if(!std::isfinite(new_bank))
				return;
			state.world.nation_set_national_bank(n, new_bank);
			auto const trade_net = state.world.market_get_export_cut(m) - state.world.market_get_import_spending(m);
			if(foreign_settlement.size() <= size_t(n.index()))
				foreign_settlement.resize(size_t(n.index()) + 1, 0.f);
			if(std::isfinite(trade_net))
				foreign_settlement[n.index()] -= trade_net;
		});
	}

	set_profile_point(state, "trade_centers_consumption");

	// Convert trade transportation demand
	concurrency::parallel_for((size_t)(0), (size_t)(state.world.market_size()), [&](auto raw_mid) {
		dcon::market_id mid{ (dcon::market_id::value_base_t)(raw_mid) };
		auto sid = state.world.market_get_zone_from_local_market(mid);
		auto demand_to_distribute = state.world.market_get_port_services_demand(mid);
		auto total_weight = state.world.market_get_total_port_capacity_weight(mid);
		if(demand_to_distribute == 0.f || total_weight == 0.f) {
			return;
		}
		province::for_each_province_in_state_instance(state, sid, [&](auto pid) {
			auto port_size = state.world.province_get_advanced_province_building_max_private_size(pid, advanced_province_buildings::list::civilian_ports);
			auto local_weight = port_size / (price_properties::service::epsilon + state.world.province_get_service_price(pid, services::list::port_capacity));
			auto local_demand_add = demand_to_distribute * local_weight / total_weight;
			auto local_demand = state.world.province_get_service_demand_forbidden_public_supply(pid, services::list::port_capacity);
			state.world.province_set_service_demand_forbidden_public_supply(pid, services::list::port_capacity, local_demand + local_demand_add);
		});
	});

	set_profile_point(state, "port_demand_conversion");

	sanity_check(state);

	// ###################
	// # MARKET CLEARING #
	// ###################

	/*
	perform actual consumption / purchasing subject to availability at markets:
	*/

#ifndef NDEBUG
	ve::fp_vector total_markets_income = 0.f;

	state.world.execute_serial_over_market([&](auto markets) {
		total_markets_income = total_markets_income - state.world.market_get_stockpile(markets, economy::money);
	});
#endif

	// labor
	concurrency::parallel_for(int32_t(0), int32_t(labor::total), [&](int32_t j) {
		province::ve_for_each_land_province(state, [&](auto ids) {
			auto supply_labor = state.world.province_get_labor_supply(ids, j);
			auto demand_labor = state.world.province_get_labor_demand(ids, j);

			// fork: reservation wage -- only the share of the pool willing to work at the
			// prevailing wage actually offers itself, so the whole matching block runs on
			// the effective supply while the sell probability stays relative to the full pool.
			auto participation = ve::fp_vector{ 1.f };
			if(reservation_wage)
				participation = ve::apply([&](dcon::province_id pid) { return labor_participation(state, pid, j); }, ids);
			auto effective_supply = supply_labor * participation;

			auto probability_buy = ve::select(demand_labor > 0.f, ve::min(1.f, effective_supply / demand_labor), 1.f);
			auto probability_sell = ve::select(effective_supply > 0.f, ve::min(1.f, demand_labor / effective_supply) * participation, 1.f);
			auto expected_probability_buy = ve::min(1.f, (effective_supply + 10.f) / (demand_labor + 10.f));
			auto expected_probability_sell = ve::min(1.f, (demand_labor + 10.f) / (effective_supply + 10.f));

#ifndef NDEBUG
			ve::apply([&](auto value) { assert(std::isfinite(value) && value >= 0.f); }, probability_sell);
			ve::apply([&](auto value) { assert(std::isfinite(value) && value >= 0.f); }, probability_buy);
			ve::apply([&](auto value) { assert(std::isfinite(value) && value >= 0.f); }, expected_probability_sell);
			ve::apply([&](auto value) { assert(std::isfinite(value) && value >= 0.f); }, expected_probability_buy);
#endif

			state.world.province_set_labor_actual_probability_to_buy(ids, j, probability_buy);
			state.world.province_set_labor_actual_probability_to_sell(ids, j, probability_sell);
			state.world.province_set_labor_expected_probability_to_buy(ids, j, expected_probability_buy);
			state.world.province_set_labor_expected_probability_to_sell(ids, j, expected_probability_sell);
		});
	});

	services::match_supply_and_demand(state);

	if(household_clearing) {
		market_household_purchase_value.assign(size_t(state.world.market_size()), 0.f);
		market_household_refund_ratio.assign(size_t(state.world.market_size()), 0.f);
		if(household_batch_settlement) {
			market_commodity_household_purchase_value.assign(
				size_t(state.world.market_size()) * size_t(state.world.commodity_size()), 0.f);
		}
	}

	state.world.execute_parallel_over_market([&](auto ids) {
		auto zones = state.world.market_get_zone_from_local_market(ids);
		auto market_capitals = state.world.state_instance_get_capital(zones);
		auto nations = state.world.state_instance_get_nation_from_state_ownership(zones);
		auto capital = state.world.nation_get_capital(nations);
		auto capital_states = state.world.province_get_state_membership(capital);
		auto capital_mask = capital_states == zones;

		// market transportation section
		auto naval_momentum = state.world.market_get_naval_transportation_supply(ids) * vic2_knots_to_km_per_day * vic2_hull_to_tonn;
		auto required_naval_momentum = state.world.market_get_naval_transportation_demand(ids);
		auto naval_momentum_satisfaction = ve::select(required_naval_momentum == 0.f, 1.f, ve::min(ve::fp_vector{1.f}, naval_momentum / required_naval_momentum));
		state.world.market_set_naval_transportation_demand_satisfaction(ids, naval_momentum_satisfaction);
#ifndef NDEBUG
		ve::apply([&](auto value) { assert(value >= 0.f && value <= 1.f); }, naval_momentum_satisfaction);
#endif

		for(uint32_t i = 1; i < total_commodities; ++i) {
			dcon::commodity_id c{ dcon::commodity_id::value_base_t(i) };

			// we do not actually consume/purchase money rgos
			if(state.world.commodity_get_money_rgo(c)) {
				continue;
			}

			auto draw_from_stockpile = state.world.nation_get_drawing_on_stockpiles(nations, c) == true;

			/*

			Currently, merhants don't want to stockpile goods.
			Instead, they purchase goods elsewhere or store unsold items to sold them locally.
			At certain point incoming items are balanced with sold items.

			*/

			auto stockpiles = state.world.market_get_stockpile(ids, c);
			auto const stock_before_clear = stockpiles;
			auto merchants_supply = state.world.market_get_stockpile_sales(ids, c);

			auto production_and_merchants_supply = state.world.market_get_supply(ids, c);
			// we draw from stockpile in capital
			// This has been disabled due to govt stockpiles work on a market-to-market basis. Drawing from stockpiles in this way has not yet been implemented
			/*auto national_stockpile = ve::select(
				capital_mask && draw_from_stockpile,
				state.world.nation_get_stockpiles(nations, c),
				0.f
			);*/
			auto total_supply = production_and_merchants_supply;
			//auto supply_from_nation_ratio = ve::select(total_supply == 0.f, 0.f, national_stockpile / total_supply);
			auto total_demand = state.world.market_get_demand(ids, c);

			auto new_actual_probability_to_buy = ve::min(1.f, ve::select(total_demand == 0.f, 0.f, total_supply / total_demand));
			auto new_actual_probability_to_sell = ve::min(1.f, ve::select(total_supply == 0.f, 0.f, total_demand / total_supply));

			auto aggregated_demand = state.world.market_get_aggregated_demand_history(ids, c);
			auto aggregated_supply = state.world.market_get_aggregated_supply_history(ids, c);

			auto new_expected_probability_to_buy = ve::min(1.f, (aggregated_supply + expected_prob_smoothing) / ve::max(ve::fp_vector{ 1e-12f }, aggregated_demand + expected_prob_smoothing));
			auto new_expected_probability_to_sell = ve::min(1.f, (aggregated_demand + expected_prob_smoothing) / ve::max(ve::fp_vector{ 1e-12f }, aggregated_supply + expected_prob_smoothing));

			auto old_expected_probability_to_buy = state.world.market_get_expected_probability_to_buy(ids, c);
			auto old_expected_probability_to_sell = state.world.market_get_expected_probability_to_sell(ids, c);

			auto expected_probability_to_buy =
				old_expected_probability_to_buy * state.defines.alice_sat_delay_factor
				+ new_expected_probability_to_buy * (1.f - state.defines.alice_sat_delay_factor);
			auto expected_probability_to_sell =
				old_expected_probability_to_sell * state.defines.alice_sat_delay_factor
				+ new_expected_probability_to_sell * (1.f - state.defines.alice_sat_delay_factor);
#ifndef NDEBUG
			ve::apply([&](auto value) { assert(value >= 0.f && value <= 1.f); }, expected_probability_to_buy);
			ve::apply([&](auto value) { assert(value >= 0.f && value <= 1.f); }, new_expected_probability_to_sell);
#endif

			state.world.market_set_expected_probability_to_buy(ids, c, expected_probability_to_buy);
			state.world.market_set_expected_probability_to_sell(ids, c, expected_probability_to_sell);

			state.world.market_set_actual_probability_to_buy(ids, c, new_actual_probability_to_buy);
			state.world.market_set_actual_probability_to_sell(ids, c, new_actual_probability_to_sell);

			state.world.market_set_consumption(ids, c, new_actual_probability_to_buy * total_demand);

			// we bought something locally
			// transaction
			// local money stockpile might go negative:
			// traders can take loans after all
			// our balance goal is to make sure that money trajectory is sane
			// there should be no +- inf in money stockpiles
			// decay stockpiles and ""gift"" the unsold supply to merchants


			state.world.market_set_stockpile(
				ids, c,
				ve::max(0.f, (
					state.world.market_get_stockpile(ids, c)
					// we sold a part of stockpile
					- merchants_supply * new_actual_probability_to_sell
					// we got unsold part of non-stockpiled supply
					+ (production_and_merchants_supply - merchants_supply) * (1.f - new_actual_probability_to_sell)
				))
			);

			auto const stock_before_spoil = state.world.market_get_stockpile(ids, c);
			state.world.market_set_stockpile(ids, c, stock_before_spoil *(1.f - daily_spoilage()));
			auto const stock_after_clear = state.world.market_get_stockpile(ids, c);
			auto const spoiled_qty = stock_before_spoil - stock_after_clear;

			//if(presimulation) {
				//state.world.market_set_stockpile(ids, c, state.world.market_get_stockpile(ids, c) + 5.f * production_and_merchants_supply);
			//}

			auto sales = state.world.market_get_sales(ids);
			auto const sold_quantity = (gross_sales_base ? production_and_merchants_supply : merchants_supply) * new_actual_probability_to_sell;
			auto const sold_value = sold_quantity * ve_price(state, ids, c);
			if(household_clearing) {
				auto const household_demand = ve::apply([&](dcon::market_id m) {
					return economy::pops::household_demand_qty(m, c);
				}, ids);
				auto const cleared_quantity = new_actual_probability_to_buy * total_demand;
				auto const household_cleared = ve::min(household_demand * new_actual_probability_to_buy, cleared_quantity);
				auto const household_value = household_cleared * ve_price(state, ids, c);
				auto const commodity_stride = size_t(state.world.commodity_size());
				auto const commodity_index = size_t(c.index());
				ve::apply([&](dcon::market_id m, float value) {
					if(m && std::isfinite(value) && value > 0.f && size_t(m.index()) < market_household_purchase_value.size()) {
						market_household_purchase_value[size_t(m.index())] += value;
						if(household_batch_settlement) {
							auto const idx = size_t(m.index()) * commodity_stride + commodity_index;
							if(idx < market_commodity_household_purchase_value.size())
								market_commodity_household_purchase_value[idx] += value;
						}
					}
				}, ids, household_value);
			}
			if(trace_econ_closure) {
				auto const price_for_trace = ve_price(state, ids, c);
				auto const cleared_quantity = new_actual_probability_to_buy * total_demand;
				auto const direct_supply = production_and_merchants_supply - merchants_supply;
				auto const merchant_sold_quantity = merchants_supply * new_actual_probability_to_sell;
				auto const direct_sold_quantity = direct_supply * new_actual_probability_to_sell;
				auto const direct_unsold_quantity = direct_supply * (1.f - new_actual_probability_to_sell);
				auto const commodity_stride = size_t(state.world.commodity_size());
				ve::apply([&](dcon::market_id m, float sold_q, float sold_v, float cleared_q, float supply_q, float merchant_q, float merchant_sold_q, float direct_sold_q, float direct_unsold_q, float price_v) {
					if(!std::isfinite(sold_q) || !std::isfinite(sold_v) || !std::isfinite(cleared_q)
						|| !std::isfinite(supply_q) || !std::isfinite(merchant_q)
						|| !std::isfinite(merchant_sold_q) || !std::isfinite(direct_sold_q)
						|| !std::isfinite(direct_unsold_q) || !std::isfinite(price_v))
						return;
					auto const idx = size_t(m.index()) * commodity_stride + size_t(c.index());
					if(idx >= econ_market_good_day.size())
						return;
					auto& row = econ_market_good_day[idx];
					row.sold_qty += sold_q;
					row.cleared_qty += cleared_q;
					row.supply_qty += supply_q;
					row.merchant_qty += merchant_q;
					row.merchant_sold_qty += merchant_sold_q;
					row.direct_sold_qty += direct_sold_q;
					row.direct_unsold_qty += direct_unsold_q;
					row.sales_value += sold_v;
					row.price = price_v;
				}, ids, sold_quantity, sold_value, cleared_quantity, total_supply, merchants_supply,
					merchant_sold_quantity, direct_sold_quantity, direct_unsold_quantity, price_for_trace);
				ve::apply([&](dcon::market_id m, float stock_before_q, float stock_after_q, float spoiled_q) {
					if(!std::isfinite(stock_before_q) || !std::isfinite(stock_after_q) || !std::isfinite(spoiled_q))
						return;
					auto const idx = size_t(m.index()) * commodity_stride + size_t(c.index());
					if(idx >= econ_market_good_day.size())
						return;
					auto& row = econ_market_good_day[idx];
					row.stock_before_clear += stock_before_q;
					row.stock_after_clear += stock_after_q;
					row.spoiled_qty += spoiled_q;
				}, ids, stock_before_clear, stock_after_clear, spoiled_qty);
			}
			state.world.market_set_sales(ids, sales + sold_value);
			if(market_cash) {
				auto const cash = ve::max(0.f, state.world.market_get_stockpile(ids, economy::money));
				auto const paid = ve::min(sold_value, cash);
				auto const purchases_now = state.world.market_get_purchases(ids);
				state.world.market_set_purchases(ids, purchases_now + paid);
			}

#ifndef NDEBUG
			ve::apply([&](auto value) { assert(std::isfinite(value)); }, state.world.market_get_stockpile(ids, c));
#endif


			// then we siphon from national stockpile:
			// there is only one capital in a country!,
			// which means that we can safely pay back for siphoned stockpile
			// and change national stockpile at the same time
			/*ve::apply([&](bool do_it, float bought_from_nation, float national_stockpile_i, dcon::nation_id nations_i, dcon::market_id ids_i) {
				if(do_it) {
					auto bought_from_nation_cost =
						bought_from_nation
						* state.world.market_get_price(ids_i, c);
					state.world.nation_set_stockpiles(nations_i, c, national_stockpile_i - bought_from_nation);
					auto treasury = state.world.nation_get_stockpiles(nations_i, economy::money);
					state.world.nation_set_stockpiles(nations_i, economy::money, treasury + bought_from_nation_cost);
				}
			}, capital_mask && draw_from_stockpile, national_stockpile * new_actual_probability_to_sell, national_stockpile, nations, ids);*/
		}

		state.world.market_set_stockpile(
			ids, economy::money,
			state.world.market_get_stockpile(ids, economy::money) * state.inflation
		);
	});

	set_profile_point(state, "clear_market");
	dump_private_construction_trace(state, trace_ymd);
	settle_household_clearing(state);
	settle_factory_inputs(state);

#ifndef NDEBUG
	state.world.execute_serial_over_market([&](auto markets) {
		total_markets_income = total_markets_income + state.world.market_get_stockpile(markets, economy::money);
	});
	state.console_log("Total markets income: " + std::to_string(total_markets_income.reduce()));
#endif // !NDEBUG

	// recalculate wealth
	state.world.execute_parallel_over_market([&](auto market){
		ve::fp_vector total;
		state.world.for_each_commodity([&](auto cid) {
			if(cid != economy::money) {
				total = total + state.world.market_get_stockpile(market, cid) * state.world.market_get_price(market, cid);
			}
		});
		state.world.market_set_wealth(market, total);
	});

	sanity_check(state);

	// ################################################################################
	// # ADJUST ACTUALLY SATISFIED DEMAND DEPENDING ON THE RESULTS OF MARKET CLEARING #
	// ################################################################################

	// updates of national purchases:
	trace_gov_cash_money_before(state);
	concurrency::parallel_for(uint32_t(0), state.world.nation_size(), [&](uint32_t i) {
		auto n = dcon::nation_id{ dcon::nation_id::value_base_t(i) };
		if(state.world.nation_get_owned_province_count(n) == 0)
			return;

		auto capital = state.world.nation_get_capital(n);
		auto capital_state = state.world.province_get_state_membership(capital);
		auto capital_market = state.world.state_instance_get_market_from_local_market(capital_state);

		// refund national employment:
		auto const treasury_before_admin_refund = state.world.nation_get_treasury(n);
		refund_demand_administration(state, n);
		auto const admin_refund = state.world.nation_get_treasury(n) - treasury_before_admin_refund;

		/*
		determine effective spending levels
		we iterate over all markets to gather contruction data
		*/
		auto nations_commodity_spending = state.world.nation_get_spending_level(n);
		float refund = 0.0f;
		float goods_refund_nominal = 0.0f;
		double gov_purchase_remaining = 0.0;
		if(gov_purchase_settlement && !is_presimulation_update() && size_t(n.index()) < gov_purchase_escrow.size())
			gov_purchase_remaining = gov_purchase_escrow[size_t(n.index())];

		for(uint32_t k = 1; k < total_commodities; ++k) {
			dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
			state.world.nation_for_each_state_control(n, [&](dcon::state_control_id soid) {
				auto local_state = state.world.state_control_get_state(soid);
				auto market = state.world.state_instance_get_market_from_local_market(local_state);
				auto sat = state.world.market_get_actual_probability_to_buy(market, c);
				auto combined_stockpile_demand = economy::combined_government_stockpile_demand(state, market, c);
				if(combined_stockpile_demand > 0.f) {
					auto const price = state.world.market_get_price(market, c);
					auto const requested_qty = double(combined_stockpile_demand)
						* double(nations_commodity_spending) * double(sat);
					double delivered_qty = requested_qty;
					if(gov_purchase_settlement && !is_presimulation_update()) {
						delivered_qty = 0.0;
						if(gov_purchase_remaining > 0.0) {
							auto const total_demand = double(state.world.market_get_demand(market, c));
							auto const government_demand = std::min(
								double(combined_stockpile_demand) * double(nations_commodity_spending),
								total_demand);
							auto const government_qty = std::max(0.0, government_demand * double(sat));
							auto const value = government_qty * double(price);
							auto const payment = std::min(value, gov_purchase_remaining);
							if(payment > 0.0 && std::isfinite(payment)) {
								auto const escrow_before = gov_purchase_remaining;
								auto const settlement = settle_seller_supply_batches(state, market, c, payment);
								auto const credited = std::min(payment, settlement.paid);
								gov_purchase_remaining = std::max(0.0, gov_purchase_remaining - credited);
								if(size_t(n.index()) < gov_purchase_escrow.size())
									gov_purchase_escrow[size_t(n.index())] = gov_purchase_remaining;
								trace_gov_settlement_good(
									state, n, market, c, payment, settlement, escrow_before, gov_purchase_remaining);
								if(value > 0.0)
									delivered_qty = government_qty * (credited / value);
								if(trace_econ_closure && size_t(market.index()) < econ_market_day.size())
									econ_market_day[size_t(market.index())].gov_receipt += float(settlement.merchant_receipt);
								if(trace_market_flow && size_t(market.index()) < market_flow_snap.size())
									market_flow_snap[size_t(market.index())].gov_receipt += float(settlement.merchant_receipt);
							}
						}
					}
					add_government_stockpile(state, n, market, c, float(std::max(0.0, delivered_qty)));
					auto delta =
						combined_stockpile_demand
						* (1.0f - sat)
						* nations_commodity_spending
						* price;
					assert(delta >= 0.f);
					refund += delta;
					goods_refund_nominal += delta;
					trace_gov_refund_good(
						state, n, market, c, combined_stockpile_demand,
						price, nations_commodity_spending, sat, delta, float(delivered_qty));
				}
			});
			
		}
		auto const refund_before_overseas = refund;

		/*
		calculate overseas penalty:
		ideally these goods would be bought in colonies
		but limit to capital for now.
		ONLY attempt to consume the goods if we control the capital state. If we do not, then we get the maximum overseas penality. This isn't ideal, but the best solution until it can be reworked
		*/

		if(state.world.state_instance_get_nation_from_state_control(capital_state) == n) {
			auto overseas_factor = state.defines.province_overseas_penalty
				* float(
					state.world.nation_get_owned_province_count(n)
					- state.world.nation_get_central_province_count(n)
				);
			auto overseas_budget = float(state.world.nation_get_overseas_spending(n)) / 100.f;
			auto overseas_budget_satisfaction = 1.f;

			if(overseas_factor > 0) {
				for(uint32_t k = 1; k < total_commodities; ++k) {
					dcon::commodity_id c{ dcon::commodity_id::value_base_t(k) };
					if(state.world.commodity_get_overseas_penalty(c) && valid_need(state, n, c)) {
						auto sat = state.world.market_get_actual_probability_to_buy(capital_market, c);
						overseas_budget_satisfaction = std::min(sat, overseas_budget_satisfaction);
						auto price_of = state.world.market_get_price(capital_market, c);
						auto delta = overseas_factor
							* (1.0f - sat) * nations_commodity_spending * price_of * overseas_budget;
						assert(delta >= 0.f);
						refund += delta;
					}
				}

				state.world.nation_set_overseas_penalty(n, overseas_budget
					* overseas_budget_satisfaction);
			} else {
				state.world.nation_set_overseas_penalty(n, 1.0f);
			}
		}
		else {
			state.world.nation_set_overseas_penalty(n, 0.0f);
		}

		// finally, pay back refund:
		auto const refund_total_nominal = refund;
		if(refund_zeroed)
			refund = 0.0f;
		auto refund_to_treasury = refund;
		double gov_purchase_refund = 0.0;
		if(gov_purchase_settlement && !is_presimulation_update()) {
			gov_purchase_refund = std::max(0.0, gov_purchase_remaining);
			// The upstream goods refund is the same unspent budget as the escrow residual.
			// Replace the former with the latter instead of crediting the treasury twice.
			auto const upstream_goods_refund = refund_zeroed ? 0.0f : goods_refund_nominal;
			refund_to_treasury = std::max(0.0f, refund_to_treasury - upstream_goods_refund)
				+ float(gov_purchase_refund);
			if(size_t(n.index()) < gov_purchase_escrow.size())
				gov_purchase_escrow[size_t(n.index())] = 0.0;
		}
		assert(std::isfinite(refund_to_treasury)
			&& std::isfinite(state.world.nation_get_treasury(n) + refund_to_treasury)
			&& refund_to_treasury >= 0.0f);
		state.world.nation_set_treasury(n, state.world.nation_get_treasury(n) + refund_to_treasury);
		if(gov_cash_trace_active() && size_t(n.index()) < gov_budget_day.size())
			gov_budget_day[size_t(n.index())].gov_purchase_refund = gov_purchase_refund;
		trace_gov_refund_nation(
			state, n, treasury_before_admin_refund, admin_refund, refund_before_overseas,
			std::max(0.f, refund_total_nominal - refund_before_overseas), refund_total_nominal,
			refund_to_treasury,
			state.world.nation_get_treasury(n));
	});
	trace_gov_cash_money_after(state);

	set_profile_point(state, "refund_nations");

	concurrency::parallel_for((size_t)(0), (size_t)(state.world.market_size()), [&](auto raw_mid) {
		dcon::market_id mid{ (dcon::market_id::value_base_t)(raw_mid) };
		auto sid = state.world.market_get_zone_from_local_market(mid);
		auto total_sat = 0.f;
		province::for_each_province_in_state_instance(state, sid, [&](auto pid) {
			auto local_price = state.world.province_get_service_price(pid, services::list::port_capacity);
			auto local_size = state.world.province_get_advanced_province_building_max_private_size(pid, advanced_province_buildings::list::civilian_ports);
			auto local_weight = local_size / (price_properties::service::epsilon + local_price);
			auto current_weight = state.world.market_get_total_port_capacity_weight(mid);

			auto bought_locally = current_weight == 0.f ? 0.f : local_weight / current_weight;
			auto local_satisfied = state.world.province_get_service_actual_probability_to_buy(pid, services::list::port_capacity);

			auto sat_contribution = bought_locally * local_satisfied;
			total_sat = total_sat + sat_contribution;
		});
		state.world.market_set_port_services_demand_satisfaction(mid, total_sat);
	});


	set_profile_point(state, "recalculate_refund_for_services");

	state.world.execute_parallel_over_market([&](auto market) {
		auto area = state.world.market_get_zone_from_local_market(market);
		auto nation = state.world.state_instance_get_nation_from_state_ownership(area);
		auto current_size = state.world.market_get_total_port_capacity(market);

		auto ships_ratio = state.world.market_get_shipbuilding_spending_ratio(market);
		auto ships_maintenance_ratio = state.world.market_get_ships_maintenance_spending_ratio(market);
		//auto income_scale = state.world.market_get_trade_house_budget_scale(market);
		auto shipping_satisfaction = state.world.market_get_naval_transportation_demand_satisfaction(market);
		auto ship_building_priority = 1.f - shipping_satisfaction;
		auto ship_building_speed = current_size / 10000.f * ship_building_priority;

		auto port_refund = 1.f - state.world.market_get_port_services_demand_satisfaction(market);

		ve::fp_vector shipbuilding_refund {0.f};
		ve::fp_vector total_port_services_demanded{ 0.f };

		ve::fp_vector total_score = 0.f;
		for(uint32_t u = 0; u < state.military_definitions.unit_base_definitions.size(); ++u) {
			dcon::unit_type_id uid = dcon::unit_type_id{ dcon::unit_type_id::value_base_t(u) };
			military::unit_definition& def = state.military_definitions.unit_base_definitions[uid];
			if(def.is_land) continue;
			if(def.type != military::unit_type::transport) continue;
			auto researched = ve::select(def.active || state.world.nation_get_active_unit(nation, uid), ve::fp_vector{ 1.f }, ve::fp_vector{ 0.f });
			ve::fp_vector ship_cost = 0.f;
			auto& costs = def.build_cost;
			for(uint8_t i = 0; i < costs.set_size; i++) {
				auto cid = costs.commodity_type[i];
				if(!cid) break;
				auto amount = costs.commodity_amounts[i];
				ship_cost = ship_cost + state.world.market_get_price(market, cid) * amount;
			}
			auto speed = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).maximum_speed; }, nation);
			auto hull = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).defence_or_hull; }, nation);
			auto score = researched * speed * hull / (price_properties::commodity::min + ship_cost);
			total_score = total_score + score;
		}
		for(uint32_t u = 0; u < state.military_definitions.unit_base_definitions.size(); ++u) {
			dcon::unit_type_id uid = dcon::unit_type_id{ dcon::unit_type_id::value_base_t(u) };
			military::unit_definition& def = state.military_definitions.unit_base_definitions[uid];
			if(def.is_land) continue;
			if(def.type != military::unit_type::transport) continue;
			auto researched = ve::select(def.active || state.world.nation_get_active_unit(nation, uid), ve::fp_vector{ 1.f }, ve::fp_vector{ 0.f });
			ve::fp_vector ship_cost = 0.f;
			auto& costs = def.build_cost;
			for(uint8_t i = 0; i < costs.set_size; i++) {
				auto cid = costs.commodity_type[i];
				if(!cid) break;
				auto amount = costs.commodity_amounts[i];
				ship_cost = ship_cost + state.world.market_get_price(market, cid) * amount;
			}
			auto speed = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).maximum_speed; }, nation);
			auto hull = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).defence_or_hull; }, nation);
			auto score = researched * speed * hull / (price_properties::commodity::min + ship_cost);
			auto weight = ve::select(total_score == 0.f, 0.f, score / total_score);
			ve::fp_vector min_satisfied = 1.f;
			for(uint8_t i = 0; i < costs.set_size; i++) {
				auto cid = costs.commodity_type[i];
				if(!cid) break;
				auto amount = costs.commodity_amounts[i];
				auto demanded_amount = ship_building_speed * amount * weight * ships_ratio;
				auto actually_bought = state.world.market_get_actual_probability_to_buy(market, cid);
				auto price = state.world.market_get_price(market, cid);
				auto refunded = demanded_amount * price * (1.f - actually_bought);
				shipbuilding_refund = shipbuilding_refund + refunded;
				min_satisfied = ve::min(min_satisfied, actually_bought);
			}
			auto ready_ships = state.world.market_get_owned_ships(market, uid);
			auto& supply_cost = def.supply_cost;
			ve::fp_vector min_satisfied_maintenance = 1.f;
			for(uint8_t i = 0; i < supply_cost.set_size; i++) {
				auto cid = supply_cost.commodity_type[i];
				if(!cid) break;
				auto amount = supply_cost.commodity_amounts[i] * cargo_ship_maintenance_reduction;
				auto actually_bought = state.world.market_get_actual_probability_to_buy(market, cid);
				auto demanded_amount = ready_ships * amount * ships_maintenance_ratio;
				auto price = state.world.market_get_price(market, cid);
				auto refunded = demanded_amount * price * (1.f - actually_bought);
				shipbuilding_refund = shipbuilding_refund + refunded;
				min_satisfied_maintenance = ve::min(min_satisfied_maintenance, actually_bought);
			}

			if(presimulation) {
				min_satisfied = 1.f;
				ship_building_speed = ship_building_speed * 10.f;
			}

			auto advance = min_satisfied * weight * ship_building_speed * ships_ratio;
			auto port_services = ready_ships * vic2_ship_crew_size;
			total_port_services_demanded = total_port_services_demanded + port_services;

			state.world.market_set_owned_ships(
				market,
				uid,
				ready_ships
				* ve::max(0.99999f, ve::min(1.f, 0.5f + min_satisfied_maintenance * ships_maintenance_ratio))
				+ advance
			);
		}


		auto total_cost_port_services = total_port_services_demanded * state.world.market_get_port_services_weighted_price(market);
		shipbuilding_refund = shipbuilding_refund + total_cost_port_services * port_refund;
		state.world.market_set_shipbuilding_refund(market, shipbuilding_refund);
	});

	set_profile_point(state, "refund_markets");

	sanity_check(state);

	advanced_province_buildings::update_profit_and_refund(state);

	set_profile_point(state, "refund and profit of advanced province buildings");

	sanity_check(state);

	/* now we know demand satisfaction and can set actual satifaction of pops and pay profit to producers */

	update_rgo_profit(state);
	set_profile_point(state, "rgo profit");

	/* prepare needs satisfaction caps */
	state.world.execute_parallel_over_pop_type([&](auto pts) {
		ve::apply([&](dcon::pop_type_id pt) {
			
			auto strata = state.world.pop_type_get_strata(pt);

			state.world.execute_serial_over_market([&](auto ids) {
				auto states = state.world.market_get_zone_from_local_market(ids);
				auto nations = state.world.state_instance_get_nation_from_state_ownership(states);

				ve::fp_vector life_mul[3] = {
					state.world.nation_get_modifier_values(
						nations, sys::national_mod_offsets::poor_life_needs) + 1.0f,
					state.world.nation_get_modifier_values(
						nations, sys::national_mod_offsets::middle_life_needs) + 1.0f,
					state.world.nation_get_modifier_values(
						nations, sys::national_mod_offsets::rich_life_needs) + 1.0f
				};
				ve::fp_vector everyday_mul[3] = {
					state.world.nation_get_modifier_values(
						nations, sys::national_mod_offsets::poor_everyday_needs) + 1.0f,
					state.world.nation_get_modifier_values(
						nations, sys::national_mod_offsets::middle_everyday_needs) + 1.0f,
					state.world.nation_get_modifier_values(
						nations, sys::national_mod_offsets::rich_everyday_needs) + 1.0f
				};
				ve::fp_vector luxury_mul[3] = {
					state.world.nation_get_modifier_values(
						nations, sys::national_mod_offsets::poor_luxury_needs) + 1.0f,
					state.world.nation_get_modifier_values(
						nations, sys::national_mod_offsets::middle_luxury_needs) + 1.0f,
					state.world.nation_get_modifier_values(
						nations, sys::national_mod_offsets::rich_luxury_needs) + 1.0f,
				};

				auto invention_factor = invention_count.get(nations) * state.defines.invention_impact_on_demand + 1.0f;

				/*

				Pops have spent money on needs assuming that they have managed to buy everything
				Now we have to adjust their savings to account for the fact that not everything is possible to buy.
				And calculate how well they actually fulfill their needs.

				The logic is fairly simple:
				W - weights
				B - base
				P - price
				S - probability to buy

				Pops needed B package of goods
				Pop have attempted to purchase W * B package of goods.
				Pop have managed to purchase S * W * B package of goods.
				It means that sum(S * W * B) / sum(B) provides us
				with a crude but usable metric of satisfaction ratio.
				The shortcoming of this metric is that sometimes certain goods
				could be required in high amount.
				For example, in vanilla content, pops require 4 units of tea.
				This volume overshadows all other needs and makes available range of satisfaction
				much less expressive among the nations with low access to tea.
				It means that sometimes we want to ignore the actual amount of  needed goods
				when calculating satisfaction.
				For these cases sum(S * W) / N might be more appropriate.
				Another, more subtle, issue with summing up weights is that
				if we want to allow pops to prioritise certain goods over other by setting the weights to be higher than 1
				then simple sum would allow to consume only one kind of goods and be fully satisfied.
				So we need a way to adjust the sum which would promote consumption of diverse goods.
				One of opportunities to do it is to divide the result by sum of squares of weights (after normalisation by the sum).
				It could work because if we consider a simplex of weights, the norm is minimal
				at the cetral point of this simplex which would correspond to all weights being equal
				which represents the situtation we want to encourage

				In the result we arrive to the following calculation of "satisfaction":
				sum(S * W) / N / sum(N * W / sum(W) * W / sum(W))
				where N is the amount of types of goods in the basket.

				Or, alternatively:
				sum(W) * sum(W) * sum(S * W) / sum(W * W) / N / N

				But as W could be shifting around, it's possible for them to become equal to zero.
				It means that we have to resolve the singularity in some way.

				As zero weights represent the situation when pop purchases nothing, it's meaningful to just set the value to zero.
				(Also it makes sense from limit W->0 viewpoint)

				Sum over W * B * P provides us with cost of 1 package of required goods
				It's precisely the price of package the pop was trying to pay.
				But only sum(S * W * B * P) was actually paid.
				So to calculate refund we have to calculate
				sum(S * W * B * P) / sum(W * B * P) ratio.

				*/

				ve::fp_vector ln_w_summed = 0.0f;
				ve::fp_vector en_w_summed = 0.0f;
				ve::fp_vector lx_w_summed = 0.0f;

				ve::fp_vector ln_ww_summed = 0.0f;
				ve::fp_vector en_ww_summed = 0.0f;
				ve::fp_vector lx_ww_summed = 0.0f;

				ve::fp_vector ln_sw = 0.0f;
				ve::fp_vector en_sw = 0.0f;
				ve::fp_vector lx_sw = 0.0f;

				//ve::fp_vector ln_wbp = 0.0f;
				//ve::fp_vector en_wbp = 0.0f;
				//ve::fp_vector lx_wbp = 0.0f;

				ve::fp_vector ln_swbp = 0.0f;
				ve::fp_vector en_swbp = 0.0f;
				ve::fp_vector lx_swbp = 0.0f;

				ve::fp_vector ln_N = 0.00f;
				ve::fp_vector en_N = 0.00f;
				ve::fp_vector lx_N = 0.00f;

				for(uint32_t i = 1; i < total_commodities; ++i) {
					dcon::commodity_id c{ dcon::commodity_id::value_base_t(i) };

					auto s = state.world.market_get_actual_probability_to_buy(ids, c);
					auto p = state.world.market_get_price(ids, c);


					auto ln_b = state.world.pop_type_get_life_needs(pt, c) * life_mul[strata];
					auto en_b = state.world.pop_type_get_everyday_needs(pt, c) * invention_factor * everyday_mul[strata];
					auto lx_b = state.world.pop_type_get_luxury_needs(pt, c) * invention_factor * luxury_mul[strata];

					ln_N = ln_N + ve::select(ln_b > 0.f, ve::fp_vector(1.f), ve::fp_vector(0.f));
					en_N = en_N + ve::select(en_b > 0.f, ve::fp_vector(1.f), ve::fp_vector(0.f));
					lx_N = lx_N + ve::select(lx_b > 0.f, ve::fp_vector(1.f), ve::fp_vector(0.f));

					auto ln_w = ve::select(ln_b > 0.f, state.world.market_get_life_needs_weights(ids, c), 0.f);
					auto en_w = ve::select(en_b > 0.f, state.world.market_get_everyday_needs_weights(ids, c), 0.f);
					auto lx_w = ve::select(lx_b > 0.f, state.world.market_get_luxury_needs_weights(ids, c), 0.f);

					ln_w_summed = ln_w_summed + ln_w;
					en_w_summed = en_w_summed + en_w;
					lx_w_summed = lx_w_summed + lx_w;

					ln_ww_summed = ln_ww_summed + ln_w * ln_w;
					en_ww_summed = en_ww_summed + en_w * en_w;
					lx_ww_summed = lx_ww_summed + lx_w * lx_w;

					ln_sw = ln_sw + s *  ln_w;
					en_sw = en_sw + s * en_w;
					lx_sw = lx_sw + s * lx_w;

					//ln_wbp = ln_wbp + ln_w * ln_b * p;
					//en_wbp = en_wbp + en_w * en_b * p;
					//lx_wbp = lx_wbp + lx_w * lx_b * p;

					ln_swbp = ln_swbp + s * ln_w * ln_b * p;
					en_swbp = en_swbp + s * en_w * en_b * p;
					lx_swbp = lx_swbp + s * lx_w * lx_b * p;
				}

				auto ideal_ln_wbp = state.world.market_get_life_needs_costs(ids, pt);
				auto ideal_en_wbp = state.world.market_get_everyday_needs_costs(ids, pt);
				auto ideal_lx_wbp = state.world.market_get_luxury_needs_costs(ids, pt);

				ln_swbp = ve::select(ideal_ln_wbp > 0.f, ln_swbp / ideal_ln_wbp, 1.f);
				en_swbp = ve::select(ideal_en_wbp > 0.f, en_swbp / ideal_en_wbp, 1.f);
				lx_swbp = ve::select(ideal_lx_wbp > 0.f, lx_swbp / ideal_lx_wbp, 1.f);

				auto ln_q = ve::min( ve::select(ln_N == 0.f, 1.f, ve::select(ln_ww_summed > 0.f, ln_w_summed * ln_w_summed * ln_sw / ln_ww_summed / ln_N / ln_N, 0.f)), 1.0f);
				auto en_q = ve::min( ve::select(en_N == 0.f, 1.f, ve::select(en_ww_summed > 0.f, en_w_summed * en_w_summed *  en_sw / en_ww_summed / en_N / en_N, 0.f)), 1.0f);
				auto lx_q = ve::min( ve::select(lx_N == 0.f, 1.f, ve::select(lx_ww_summed > 0.f, lx_w_summed * lx_w_summed *  lx_sw / lx_ww_summed / lx_N / lx_N, 0.f)), 1.0f);

#ifndef NDEBUG
				ve::apply([](float life, float everyday, float luxury) {
					assert(life >= 0.f /* && life <= 1.f */);
					assert(everyday >= 0.f /*&& everyday <= 1.f */ );
					assert(luxury >= 0.f /*&& luxury <= 1.f */ );
				}, ln_swbp, en_swbp, lx_swbp);
				ve::apply([](float life, float everyday, float luxury) {
					assert(life >= 0.f && life <= 1.f);
					assert(everyday >= 0.f && everyday <= 1.f);
					assert(luxury >= 0.f && luxury <= 1.f);
				}, ln_q, en_q, lx_q);
				/*
				The tests showed that these values are really close, so it would be nice to test using them instead of recalculating them
				*/
				//ve::apply([](float A, float B) { assert(abs(A - B) < 1.f); }, ideal_ln_wbp, ln_wbp);
				//ve::apply([](float A, float B) { assert(abs(A - B) < 1.f); }, ideal_en_wbp, en_wbp);
				//ve::apply([](float A, float B) { assert(abs(A - B) < 1.f); }, ideal_lx_wbp, lx_wbp);
#endif // !NDEBUG

				// probability to increase corresponding satisfaction
				state.world.market_set_satisfied_ratio_of_max_life_needs(ids, pt, ln_q);
				state.world.market_set_satisfied_ratio_of_max_everyday_needs(ids, pt, en_q);
				state.world.market_set_satisfied_ratio_of_max_luxury_needs(ids, pt, lx_q);

				// ratio of actually spent money to calculate cashback
				state.world.market_set_satisfied_ratio_of_demanded_life_needs(ids, pt, ve::min(1.f, ln_swbp));
				state.world.market_set_satisfied_ratio_of_demanded_everyday_needs(ids, pt, ve::min(1.f, en_swbp));
				state.world.market_set_satisfied_ratio_of_demanded_luxury_needs(ids, pt, ve::min(1.f, lx_swbp));
			});
		}, pts);
	});


	/*
	Here we do a much more simple and self-explanatory computation.
	*/
	if(state.world.consumption_category_size() != 0) {
		state.world.execute_parallel_over_market([&](auto ids) {
			state.world.for_each_consumption_category([&](auto cat_id) {
				ve::fp_vector total_demanded{ 0.f };
				ve::fp_vector total_bought{ 0.f };
				state.world.for_each_commodity([&](auto c) {
					auto price = state.world.market_get_price(ids, c);
					auto index = c.index() + cat_id.index() * state.world.commodity_size();
					auto consumption_weight = state.world.consumption_category_get_weights(cat_id, c);
					auto w = state.world.market_get_local_consumption_weights(ids, index);
					auto satisfied_demand = state.world.market_get_actual_probability_to_buy(ids, c);
					total_demanded = total_demanded + price * consumption_weight * w;
					total_bought = total_bought + satisfied_demand * price * consumption_weight * w;
				});
				state.world.market_set_satisfied_demand_ratio_per_consumption_category(ids, cat_id,
					ve::select(total_demanded == 0.f, 0.f, total_bought / total_demanded)
				);
			});
		});
	}

	sanity_check(state);

	// update needs satisfaction depending on actually available goods and services:

	auto refund_escrow_buffer = state.world.pop_make_vectorizable_float_buffer();
	state.world.execute_parallel_over_pop([&](auto ids) {
		auto province = state.world.pop_get_province_from_pop_location(ids);
		auto local_state = state.world.province_get_state_membership(province);
		auto local_market = state.world.state_instance_get_market_from_local_market(local_state);
		auto local_nation = state.world.province_get_nation_from_province_ownership(province);
		auto invalid = local_nation == dcon::nation_id {};
		auto pop_type = state.world.pop_get_poptype(ids);
		if(refund_from_escrow || household_clearing)
			refund_escrow_buffer.set(ids, ve::fp_vector{ 0.f });

		if (state.world.consumption_category_size() == 0) {
			auto ln_satisfaction = ve::apply([&](auto market, auto pt) {
				return state.world.market_get_satisfied_ratio_of_max_life_needs(market, pt);
			}, local_market, pop_type);
			auto en_satisfaction = ve::apply([&](auto market, auto pt) {
				return state.world.market_get_satisfied_ratio_of_max_everyday_needs(market, pt);
			}, local_market, pop_type);
			auto lx_satisfaction = ve::apply([&](auto market, auto pt) {
				return state.world.market_get_satisfied_ratio_of_max_luxury_needs(market, pt);
			}, local_market, pop_type);

			auto ln_spent = ve::apply([&](auto market, auto pt) {
				return state.world.market_get_satisfied_ratio_of_demanded_life_needs(market, pt);
			}, local_market, pop_type);
			auto en_spent = ve::apply([&](auto market, auto pt) {
				return state.world.market_get_satisfied_ratio_of_demanded_everyday_needs(market, pt);
			}, local_market, pop_type);
			auto lx_spent = ve::apply([&](auto market, auto pt) {
				return state.world.market_get_satisfied_ratio_of_demanded_luxury_needs(market, pt);
			}, local_market, pop_type);

			// return money which were not actually spent
			{
				auto ln_cost = ve::apply([&](auto market, auto pt) {
					return state.world.market_get_life_needs_costs(market, pt);
				}, local_market, pop_type);
				auto en_cost = ve::apply([&](auto market, auto pt) {
					return state.world.market_get_everyday_needs_costs(market, pt);
				}, local_market, pop_type);
				auto lx_cost = ve::apply([&](auto market, auto pt) {
					return state.world.market_get_luxury_needs_costs(market, pt);
				}, local_market, pop_type);

				auto pop_size = state.world.pop_get_size(ids);
				auto unspent_money = household_clearing
					? ve::fp_vector{ 0.f }
					: (refund_paid_only
						? ln_cost * ln_spent * (1.f - ln_satisfaction) * demand_life.get(ids)
							+ en_cost * en_spent * (1.f - en_satisfaction) * demand_everyday.get(ids)
							+ lx_cost * lx_spent * (1.f - lx_satisfaction) * demand_luxury.get(ids)
						: ln_cost * (1.f - ln_spent) * demand_life.get(ids)
							+ en_cost * (1.f - en_spent) * demand_everyday.get(ids)
							+ lx_cost * (1.f - lx_spent) * demand_luxury.get(ids));

				auto savings = state.world.pop_get_savings(ids);
				state.world.pop_set_savings(ids, savings + unspent_money);
				if(refund_from_escrow && !household_clearing)
					refund_escrow_buffer.set(ids, refund_escrow_buffer.get(ids) + unspent_money);
			}
			auto satisfaction = state.world.pop_get_satisfaction(ids);
			auto satisfaction_gain =
				ve::min(1.f, potential_ratio_life.get(ids) * ln_satisfaction)
				+ ve::min(1.f, potential_ratio_everyday.get(ids) * en_satisfaction)
				+ ve::min(1.f, potential_ratio_luxury.get(ids) * lx_satisfaction);
			satisfaction = satisfaction * 0.999f + satisfaction_gain * 0.001f / 3.f;

			state.world.pop_set_satisfaction(ids, satisfaction);
		} else {
			ve::fp_vector total_satisfaction_from_categories{ 0.f };
			state.world.for_each_consumption_category([&](auto cat_id) {
				auto cost = state.world.market_get_cost_per_consumption_category(local_market, cat_id);
				auto actually_bought = state.world.market_get_satisfied_demand_ratio_per_consumption_category(local_market, cat_id);
				auto demanded = demand_consumption_category[cat_id.index()].get(ids);
				// fork: refunds are paid only for what was actually paid, and an escrowed
				// household pass must not double-refund on top of the batch settlement.
				// upstream: satisfaction is scored against the per-pop needs scale, so a
				// large pop does not drown the score in its own size.
				auto pop_size = state.world.pop_get_size(ids);
				auto multiplier = (pop_size + 1.f) / state.defines.alice_needs_scaling_factor;
				auto refund = household_clearing ? 0.f : (refund_zeroed ? 0.f : (1.f - actually_bought) * cost * demanded);
				auto savings = state.world.pop_get_savings(ids);
				state.world.pop_set_savings(ids, savings + refund);
				if(refund_from_escrow && !household_clearing)
					refund_escrow_buffer.set(ids, refund_escrow_buffer.get(ids) + refund);
				total_satisfaction_from_categories = total_satisfaction_from_categories + actually_bought * demanded / multiplier * state.world.consumption_category_get_satisfaction_score(cat_id);
			});
			auto satisfaction = state.world.pop_get_satisfaction(ids);
			satisfaction = satisfaction * 0.999f + total_satisfaction_from_categories * 0.001f;
			state.world.pop_set_satisfaction(ids, satisfaction);
		}

		{
			auto literacy = pop_demographics::get_literacy(state, ids);
			auto old_literacy = literacy;

			auto literacy_sat_paid = state.world.province_get_service_actual_probability_to_buy(province, services::list::education);
			auto literacy_sat_public = state.world.province_get_service_actual_probability_to_obtain_for_free(province, services::list::education);
			auto housing_sat = state.world.province_get_service_actual_probability_to_buy(province, services::list::urban_housing);

			literacy =
				literacy
				+ (
					potential_ratio_education_public.get(ids)
					* literacy_sat_public
					+ potential_ratio_education_private.get(ids)
					* literacy_sat_paid
					- 0.9f
				)
				* pop_demographics::pop_u16_scaling;
			pop_demographics::set_literacy(state, ids, ve::select(invalid, old_literacy, ve::min(1.f, ve::max(0.f, literacy))));

			/*

			Return back money:
			Calculate desired

			*/

			{
				// education
				auto paid_back = refund_zeroed ? 0.f : demand_paid_education.get(ids) * (1.f - literacy_sat_paid) * state.world.province_get_service_price(province, services::list::education);
				auto savings = state.world.pop_get_savings(ids);
				state.world.pop_set_savings(ids, savings + paid_back);
				if(refund_from_escrow)
					refund_escrow_buffer.set(ids, refund_escrow_buffer.get(ids) + paid_back);
			}

			{
				// housing
				auto paid_back = refund_zeroed ? 0.f : demand_housing.get(ids) * (1.f - housing_sat) * state.world.province_get_service_price(province, services::list::urban_housing);
				auto savings = state.world.pop_get_savings(ids);
				state.world.pop_set_savings(ids, savings + paid_back);
				if(refund_from_escrow)
					refund_escrow_buffer.set(ids, refund_escrow_buffer.get(ids) + paid_back);
			}
		}
		if(household_clearing) {
			auto const escrow = ve::apply([](dcon::pop_id p) {
				return economy::pops::household_goods_escrow(p);
			}, ids);
			auto const refund_ratio = ve::apply([](dcon::market_id m) {
				return m.index() >= 0 && size_t(m.index()) < market_household_refund_ratio.size()
					? market_household_refund_ratio[size_t(m.index())]
					: 0.f;
			}, local_market);
			auto const goods_refund = escrow * refund_ratio;
			auto savings = state.world.pop_get_savings(ids);
			state.world.pop_set_savings(ids, savings + goods_refund);
			refund_escrow_buffer.set(ids, refund_escrow_buffer.get(ids) + goods_refund);
		}
	});

	if(refund_from_escrow || household_clearing) {
		std::vector<double> market_refund(size_t(state.world.market_size()), 0.0);
		state.world.execute_serial_over_pop([&](auto ids) {
			auto province = state.world.pop_get_province_from_pop_location(ids);
			auto local_state = state.world.province_get_state_membership(province);
			auto market = state.world.state_instance_get_market_from_local_market(local_state);
			auto size = state.world.pop_get_size(ids);
			ve::apply([&](float sz, float r, dcon::market_id m) {
				if(sz > 0.f && std::isfinite(r) && r > 0.f && m.index() >= 0 && size_t(m.index()) < market_refund.size())
					market_refund[size_t(m.index())] += double(r);
			}, size, refund_escrow_buffer.get(ids), market);
		});
		state.world.for_each_market([&](dcon::market_id m) {
			auto const red = market_refund[size_t(m.index())];
			if(red > 0.0) {
				auto const cur = double(state.world.market_get_stockpile(m, economy::money));
				state.world.market_set_stockpile(m, economy::money, float(cur - red));
			}
		});
	}

	set_profile_point(state, "satisfaction_update");

	sanity_check(state);

	// finally we can move to production:

	// ##########
	// # SUPPLY #
	// ##########

	concurrency::parallel_invoke(
		[&]() {
			services::reset_supply(state);
		},
		[&]() {
			for(int32_t i = 0; i < labor::total; i++) {
				province::ve_for_each_land_province(state, [&](auto markets) {
					state.world.province_set_labor_supply(markets, i, 0.f);
				});
			}
		},
		[&]() {
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				state.world.execute_serial_over_market([&](auto markets) {
					auto old_supply = state.world.market_get_supply(markets, c);
					auto old_aggregated_supply = state.world.market_get_aggregated_supply_history(markets, c);
					if(presimulation) {
						state.world.market_set_aggregated_supply_history(markets, c, old_aggregated_supply * 0.001f + old_supply * 0.999f);
					} else {
						state.world.market_set_aggregated_supply_history(markets, c, old_aggregated_supply * 0.8f + old_supply * 0.2f);
					}

					state.world.market_set_supply(markets, c, ve::fp_vector{});
					state.world.market_set_import(markets, c, ve::fp_vector{});
					state.world.market_set_export(markets, c, ve::fp_vector{});
				});
			});
		},
		[&]() {
			state.world.execute_serial_over_market([&](auto markets) {
				state.world.market_set_arbitrage(markets, 0.f);
				state.world.market_set_export_cut(markets, 0.f);
				state.world.market_set_import_spending(markets, 0.f);
				state.world.market_set_tariff_collected(markets, 0.f);
				state.world.market_set_naval_transportation_supply(markets, 0.f);
				state.world.market_set_land_transportation_supply(markets, 0.f);
			});
		}
	);

	// at this stage we record supply
	// old supply is invalidated

	// we can't handle each trade good separately: they do influence common markets
	// todo: split the logic so some part of it could be done in parallel
	//
	// register trade supply

#ifndef NDEBUG
	float total_trade_paid = 0.f;
	float total_merchant_cut = 0.f;
#endif // !NDEBUG

	set_profile_point(state, "create trade buffers");

	fill_trade_buffers(state,
		export_tariff_buffer,
		import_tariff_buffer,
		presimulation
	);

	set_profile_point(state, "set and sum up trade buffers into per market data");

	// we bought something: register supply from stockpiles:

	reset_seller_supply_batches(state);
	state.world.for_each_commodity([&](dcon::commodity_id c) {
		state.world.execute_serial_over_market([&](auto markets) {
			state.world.market_set_supply(markets, c, ve::fp_vector{});
			if(!state.world.commodity_get_money_rgo(c)) {
				auto stockpiles = state.world.market_get_stockpile(markets, c);
				auto states = state.world.market_get_zone_from_local_market(markets);
				auto capitals = state.world.state_instance_get_capital(states);
				auto price = ve_price(state, markets, c);
				auto median_price = state.world.commodity_get_median_price(c);
				auto confidence = state.world.market_get_price_confidence(markets, c);
				auto current_merchants_supply = state.world.market_get_stockpile_sales(markets, c);

				auto wealth = state.world.market_get_wealth(markets);
				auto accumulated_commodity_wealth = stockpiles * price;
				auto wealth_ratio = (1.f + accumulated_commodity_wealth) / (1.f + wealth);

				auto funds = state.world.market_get_stockpile(markets, economy::money);
				auto desired_funds = wealth;
				auto desired_sales_worth = ve::max(ve::fp_vector{ 0.f }, desired_funds - funds) * wealth_ratio;
				auto desired_sales = desired_sales_worth / (price + price_properties::commodity::min);

				auto historical_demand = state.world.market_get_aggregated_demand_history(markets, c);
				auto historical_supply = state.world.market_get_aggregated_supply_history(markets, c);
				auto historical_chance_to_sell = state.world.market_get_expected_probability_to_sell(markets, c);
				auto historical_chance_to_buy = state.world.market_get_expected_probability_to_buy(markets, c);

				auto stockpile_safety = ve::select(
					current_merchants_supply == 0.f,
					ve::fp_vector{ 1.f },
					ve::min(ve::fp_vector{ 1.f }, stockpiles * stockpile_to_supply / current_merchants_supply)
				);
				auto stockpile_filled = ve::select(
					current_merchants_supply == 0.f,
					ve::fp_vector{ 1.f },
					ve::max(ve::fp_vector{ 1.f }, stockpiles * stockpile_to_supply / current_merchants_supply) - 1.f
				);

				stockpile_safety = ve::min(ve::fp_vector{ 1.f }, stockpile_safety * stockpile_safety + (1.f - confidence));

				auto historical_balance =
					historical_demand * (2.f - historical_chance_to_buy)
					- (historical_supply - current_merchants_supply) * (2.f - historical_chance_to_sell);
				auto get_rid_of_stockpiles = 10.f * (1.f + wealth_ratio) * (historical_chance_to_sell + 0.01f) * stockpiles * stockpile_to_supply;
				auto preserve_stockpiles_for_future = - 10.f * current_merchants_supply;

				auto market_is_unbalanced = (1.1f - confidence * historical_chance_to_buy * historical_chance_to_sell) * 10.f;
				auto stockpile_is_running_out = ve::max(ve::fp_vector{ 0.f }, current_merchants_supply / (0.01f + stockpiles * stockpile_to_supply) - 1.f);
				auto stockpile_is_too_big = ve::max(ve::fp_vector{ 0.f }, stockpiles * stockpile_to_supply / (0.01f + current_merchants_supply) - 1.f);

				auto total_score = market_is_unbalanced + stockpile_is_running_out + stockpile_is_too_big;

				auto target = (
					get_rid_of_stockpiles * stockpile_is_too_big
					+ preserve_stockpiles_for_future * stockpile_is_running_out
				) / total_score;

				ve::fp_vector price_release{};
				if(stock_release_price) {
					auto const reference_cost = ve::max(ve::fp_vector{ state.world.commodity_get_cost(c) }, ve::fp_vector{ economy::price_properties::commodity::min });
					auto const release_ratio = ve::max(ve::fp_vector{ 0.f }, price) / reference_cost;
					price_release = ve::apply(
						[](dcon::market_id, float const demand, float const ratio) {
							return demand * std::pow(ratio, stock_release_elasticity);
						}, markets, historical_demand, release_ratio);
				}
				auto next_merchants_supply = stock_release_price
					? ve::min(stockpiles, ve::max(ve::fp_vector{ 0.f }, price_release))
					: ve::min(ve::max(historical_demand * 0.1f, stockpiles * stockpile_to_supply), current_merchants_supply * 0.5f + historical_balance * 0.4f + target * 0.10f); //+ desired_sales * 0.000002f ;

					if(stockpile_offer_lower_bound) {
						auto const lower_bound = ve::max(historical_demand * 0.1f, stockpiles * stockpile_to_supply);
						next_merchants_supply = ve::max(lower_bound, ve::min(next_merchants_supply, stockpiles));
					}

					if(stockpile_price_response) {
						auto const replacement_cost = state.world.commodity_get_cost(c);
						auto const reference_cost = ve::max(ve::fp_vector{ replacement_cost }, ve::fp_vector{ price_properties::commodity::min });
						auto const price_ratio = price / reference_cost;
						auto const response = (2.f * price_ratio) / (1.f + price_ratio);
						next_merchants_supply = next_merchants_supply * response;
					}

				auto bounded_next_merchants_supply = ve::min(stockpiles, ve::max(0.f, next_merchants_supply));
				state.world.market_set_stockpile_sales(markets, c, bounded_next_merchants_supply);
				state.world.market_set_supply(markets, c, state.world.market_get_supply(markets, c) + bounded_next_merchants_supply);
				ve::apply([&](dcon::market_id market, float quantity) {
					record_seller_supply_batch(
						state, market, c, dcon::province_id{}, quantity, economy_reason::stockpile);
				}, markets, bounded_next_merchants_supply);

				if(
					presimulation
					&& state.world.commodity_get_actually_exists_in_nature(c)
					&& state.world.commodity_get_rgo_amount(c) > 0.f
				) {
					if(presim_stockpile_band || presim_stockpile_1y) {
						auto const demand = ve::max(historical_demand, state.world.market_get_demand(markets, c));
						auto const min_days = presim_stockpile_1y ? 180.f : 7.f;
						auto const max_days = presim_stockpile_1y ? 365.f : 30.f;
						auto const target_min = demand * min_days;
						auto const target_max = demand * max_days;
						auto const current = state.world.market_get_stockpile(markets, c);
						state.world.market_set_stockpile(markets, c, ve::min(ve::max(current, target_min), target_max));
					} else {
						state.world.market_set_stockpile(markets, c, ve::max(
							ve::min(ve::fp_vector{365.f}, (2.f - confidence) * historical_demand / stockpile_to_supply),
							state.world.market_get_stockpile(markets, c)
						));
					}
				}
			}
		});
	});

	set_profile_point(state, "stockpile trade");

	sanity_check(state);

	// labor supply
	{
		// very simple labor distribution for now:
		// just follow wages proportionally and reduce supply when wages are small

		// LOCAL EXPERIMENT (ALICE_EXP_VALUE_ADDED_WAGE): province factory value added per worker.
		static ve::vectorizable_buffer<float, dcon::province_id> value_added_wage_buffer(uint32_t(1));
		static uint32_t value_added_wage_provinces = 1;
		if(value_added_wage) {
			if(state.world.province_size() > value_added_wage_provinces) {
				value_added_wage_buffer = state.world.province_make_vectorizable_float_buffer();
				value_added_wage_provinces = state.world.province_size();
			}
			state.world.for_each_province([&](dcon::province_id p) {
				double va = 0.0;
				double emp = 0.0;
				for(auto fl : state.world.province_get_factory_location(p)) {
					auto fac = fl.get_factory();
					auto ex = explain_last_factory_profit(state, fac);
					va += double(ex.output + ex.subsidy - ex.inputs);
					emp += double(economy::factory_total_employment(state, fac));
				}
				auto const w = emp > 0.0
					? float(double(value_added_labor_share) * std::max(0.0, va / emp))
					: 0.f;
				value_added_wage_buffer.set(p, std::isfinite(w) ? w : 0.f);
			});
		}

		state.world.execute_parallel_over_province([&](auto ids) {
			auto states = state.world.province_get_state_membership(ids);
			auto markets = state.world.state_instance_get_market_from_local_market(states);
			auto target_wage = value_added_wage
				? value_added_wage_buffer.get(ids) + ve::fp_vector{ economy::price_properties::labor::min }
				: state.world.market_get_life_needs_costs(markets, state.culture_definitions.primary_factory_worker)
					/ state.defines.alice_needs_scaling_factor
					* labor_greed_life
					+ economy::price_properties::labor::min;

			auto no_education = state.world.province_get_labor_price(ids, labor::no_education);
			// LOCAL EXPERIMENT: the 5% cap is tied to the no-education wage and would neutralise
			// the value-added target; keep upstream behaviour when the switch is off.
			if(!value_added_wage) {
				target_wage = ve::min(target_wage, no_education * 0.05f);
			}
			auto basic_education = state.world.province_get_labor_price(ids, labor::basic_education);
			auto high_education = state.world.province_get_labor_price(ids, labor::high_education);
			auto high_education_and_accepted = state.world.province_get_labor_price(ids, labor::high_education_and_accepted);

			target_wage = target_wage * target_wage;
			no_education = no_education * no_education;
			basic_education = basic_education * basic_education;
			high_education = high_education * high_education;
			high_education_and_accepted = high_education_and_accepted * high_education_and_accepted;


			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::rgo_worker_no_education,
				ve::select((no_education + target_wage ) > 0.f, no_education / (no_education + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::rgo_worker_no_education) * 0.9f
			);

			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::primary_no_education,
				ve::select((no_education + basic_education + target_wage ) > 0.f, no_education / (no_education + basic_education + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::primary_no_education) * 0.9f
			);

			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::high_education_accepted_no_education,
				ve::select((no_education + basic_education + high_education + high_education_and_accepted + target_wage ) > 0.f, no_education / (no_education + basic_education + high_education + high_education_and_accepted + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_accepted_no_education) * 0.9f
			);

			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::high_education_not_accepted_no_education,
				ve::select((no_education + basic_education + high_education + target_wage ) > 0.f, no_education / (no_education + basic_education + high_education + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_not_accepted_no_education) * 0.9f
			);

			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::primary_basic_education,
				ve::select((no_education + basic_education + target_wage ) > 0.f, basic_education / (no_education + basic_education + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::primary_basic_education) * 0.9f
			);

			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::high_education_accepted_basic_education,
				ve::select((no_education + basic_education + high_education + high_education_and_accepted + target_wage ) > 0.f, basic_education / (no_education + basic_education + high_education + high_education_and_accepted + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_accepted_basic_education) * 0.9f
			);

			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::high_education_not_accepted_basic_education,
				ve::select((no_education + basic_education + high_education + target_wage ) > 0.f, basic_education / (no_education + basic_education + high_education + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_not_accepted_basic_education) * 0.9f
			);

			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::high_education_accepted_high_education,
				ve::select((no_education + basic_education + high_education + high_education_and_accepted + target_wage ) > 0.f, high_education / (no_education + basic_education + high_education + high_education_and_accepted + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_accepted_high_education) * 0.9f
			);

			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::high_education_not_accepted_high_education,
				ve::select((no_education + basic_education + high_education + target_wage ) > 0.f, high_education / (no_education + basic_education + high_education + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_not_accepted_high_education) * 0.9f
			);

			state.world.province_set_pop_labor_distribution(
				ids,
				pop_labor::high_education_accepted_high_education_accepted,
				ve::select((no_education + basic_education + high_education + high_education_and_accepted + target_wage ) > 0.f, high_education_and_accepted / (no_education + basic_education + high_education + high_education_and_accepted + target_wage ), ve::fp_vector{0.f}) * 0.1f
				+ state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_accepted_high_education_accepted) * 0.9f
			);

			auto n = state.world.province_get_nation_from_province_ownership(ids);

			auto total_rgo_workers = ve::fp_vector{ 0.f };
			state.world.for_each_pop_type([&](dcon::pop_type_id ptid) {
				if(
					state.world.pop_type_get_is_paid_rgo_worker(ptid)
					|| ptid == state.culture_definitions.slaves
				) {
					total_rgo_workers = total_rgo_workers + state.world.province_get_demographics(ids, demographics::to_key(state, ptid));
				}
			});

			auto total_primary = state.world.province_get_demographics(ids, demographics::to_key(state, state.culture_definitions.primary_factory_worker));
			auto total_guild_education = state.world.province_get_demographics(ids, demographics::to_key(state, state.culture_definitions.artisans));


			auto total_high_education = ve::apply([&](auto p, auto n) {
				auto total = 0.f;
				for(auto pl : state.world.province_get_pop_location(p)) {
					auto not_accepted = !state.world.nation_get_accepted_cultures(n, pl.get_pop().get_culture())
						&& state.world.nation_get_primary_culture(n) != pl.get_pop().get_culture().id;

					if(state.culture_definitions.secondary_factory_worker == pl.get_pop().get_poptype()) {
						if(not_accepted)
							total += pl.get_pop().get_size();
					} else if(pl.get_pop().get_poptype() == state.culture_definitions.bureaucrat) {
						if(not_accepted)
							total += pl.get_pop().get_size();
					} else if(pl.get_pop().get_poptype() == state.culture_definitions.clergy) {
						if(not_accepted)
							total += pl.get_pop().get_size();
					}
				}
				return total;
			}, ids, n);

			auto total_high_education_and_accepted = ve::apply([&](auto p, auto n) {
				auto total = 0.f;
				for(auto pl : state.world.province_get_pop_location(p)) {
					auto accepted = state.world.nation_get_accepted_cultures(n, pl.get_pop().get_culture())
						|| state.world.nation_get_primary_culture(n) == pl.get_pop().get_culture().id;

					if(state.culture_definitions.secondary_factory_worker == pl.get_pop().get_poptype()) {
						if(accepted)
							total += pl.get_pop().get_size();
					} else if(pl.get_pop().get_poptype() == state.culture_definitions.bureaucrat) {
						if(accepted)
							total += pl.get_pop().get_size();
					} else if(pl.get_pop().get_poptype() == state.culture_definitions.clergy) {
						if(accepted)
							total += pl.get_pop().get_size();
					}
				}
				return total;
			}, ids, n);

			state.world.province_set_labor_supply(
				ids, labor::no_education,
				total_rgo_workers * state.world.province_get_pop_labor_distribution(ids, pop_labor::rgo_worker_no_education)
				+ total_primary * state.world.province_get_pop_labor_distribution(ids, pop_labor::primary_no_education)
				+ total_high_education * state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_not_accepted_no_education)
				+ total_high_education_and_accepted * state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_accepted_no_education)
			);
			state.world.province_set_labor_supply(
				ids, labor::basic_education,
				total_primary * state.world.province_get_pop_labor_distribution(ids, pop_labor::primary_basic_education)
				+ total_high_education * state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_not_accepted_basic_education)
				+ total_high_education_and_accepted * state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_accepted_basic_education)
			);
			state.world.province_set_labor_supply(
				ids, labor::high_education,
				total_high_education * state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_not_accepted_high_education)
				+ total_high_education_and_accepted * state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_accepted_high_education)
			);
			state.world.province_set_labor_supply(
				ids, labor::guild_education,
				total_guild_education
			);
			state.world.province_set_labor_supply(
				ids, labor::high_education_and_accepted,
				total_high_education_and_accepted * state.world.province_get_pop_labor_distribution(ids, pop_labor::high_education_accepted_high_education_accepted)
			);
		});
	}

	set_profile_point(state, "labor supply");

	update_pops_employment(state);

	set_profile_point(state, "employment");

	sanity_check(state);

	// produce goods and services

	update_artisan_production(state);

	set_profile_point(state, "artisans production");

	advanced_province_buildings::update_production(state);

	set_profile_point(state, "apb production");

	update_factories_production(state);

	set_profile_point(state, "factories production");

	update_rgo_production(state);

	set_profile_point(state, "rgo production");

	for(auto n : state.world.in_nation) {
		update_production_administration(state, n);
	}

	set_profile_point(state, "admin production");

	state.world.execute_parallel_over_market([&](auto market) {
		auto area = state.world.market_get_zone_from_local_market(market);
		auto nation = state.world.state_instance_get_nation_from_state_ownership(area);
		/*
			A little bit of free shipping to avoid deadlocks.
		*/
		state.world.market_set_naval_transportation_supply(market, 1.f);
		for(uint32_t u = 0; u < state.military_definitions.unit_base_definitions.size(); ++u) {
			dcon::unit_type_id uid = dcon::unit_type_id{ dcon::unit_type_id::value_base_t(u) };
			military::unit_definition& def = state.military_definitions.unit_base_definitions[uid];
			if(def.is_land) continue;
			if(def.type != military::unit_type::transport) continue;

			auto speed = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).maximum_speed; }, nation);
			auto hull = ve::apply([&](dcon::nation_id n) { return state.world.nation_get_unit_stats(n, uid).defence_or_hull; }, nation);
			auto momentum_per_ship = speed * hull;
			auto ready_ships = ve::floor(state.world.market_get_owned_ships(market, uid));

			auto existing_momentum = state.world.market_get_naval_transportation_supply(market);
			state.world.market_set_naval_transportation_supply(market, existing_momentum + momentum_per_ship * ready_ships);
		}
	});

	set_profile_point(state, "transportation production");

	// ####################
	// # PAYMENTS TO POPS #
	// ####################

	static ve::vectorizable_buffer<float, dcon::pop_id> income_buffer(uint32_t(1));
	{
		static uint32_t old_count = 1;
		auto new_count = state.world.pop_size();
		if(new_count > old_count) {
			income_buffer = state.world.pop_make_vectorizable_float_buffer();
			old_count = new_count;
		}
	}
	

	state.world.execute_serial_over_pop([&](auto p) {
		income_buffer.set(p, -state.world.pop_get_savings(p));
	});

	/*
	Start with updating rgo/factory "banks"
	*/

	if(financed_wage) {
		if(factory_bank_start.size() < size_t(state.world.province_size()))
			factory_bank_start.assign(size_t(state.world.province_size()), 0.f);
		static bool factory_bank_start_seeded = false;
		if(!factory_bank_start_seeded) {
			factory_bank_start_seeded = true;
			state.world.for_each_province([&](dcon::province_id p) {
				factory_bank_start[size_t(p.index())] = state.world.province_get_factory_bank(p);
			});
		}
	}

	float wage_scale = 1.f;
	if(wage_conservation && wage_debit_prev > 1e-9 && wage_credit_prev > 0.0)
		wage_scale = float(wage_credit_prev / wage_debit_prev);
	if(wage_conservation) {
		static bool dbg_once = false;
		auto const ymd = state.current_date.to_ymd(state.start_date);
		if(ymd.day == 1) {
			fprintf(stderr, "WAGEDBG %04d-%02d-%02d cons=%d credit_prev=%.6g debit_prev=%.6g scale=%.6g\n",
				ymd.year, ymd.month, ymd.day, wage_conservation ? 1 : 0, wage_credit_prev, wage_debit_prev, wage_scale);
			fflush(stderr);
		}
	}
	if(wage_conservation && province_wage_debit_cache.size() < size_t(state.world.province_size()))
		province_wage_debit_cache.assign(size_t(state.world.province_size()), 0.f);
	if(factory_input_settlement_active() && !is_presimulation_update())
		ensure_factory_input_escrow_storage(state);

	province::for_each_market_province_parallel_over_market(state, [&](dcon::market_id mid, dcon::state_instance_id sid, dcon::province_id pid){
		auto province_factory_wage_bill = 0.f;
		{
			auto total_factory_profit = 0.f;
			auto total_input_cost = 0.f;
			auto total_wage_bill = 0.f;
			// FACTORIES
			for(auto f : state.world.province_get_factory_location(pid)) {
				auto fac = f.get_factory();
				auto profit = explain_last_factory_profit(state, fac);
				state.world.factory_set_profit(fac.id, profit.profit);
				total_factory_profit += profit.profit;
				total_input_cost += profit.inputs;
				if(factory_input_settlement_active() && !is_presimulation_update())
					record_factory_input_escrow(state, pid, mid, fac.id, profit.inputs);
				total_wage_bill += profit.wages;
			}

			if(wage_conservation_trace)
				wage_debit_day += double(total_wage_bill);
			province_factory_wage_bill = total_wage_bill;
			if(wage_conservation && wage_scale != 1.f)
				total_wage_bill *= wage_scale;
			auto current_bank = state.world.province_get_factory_bank(pid);
			if(wage_conservation && wage_credit_bound) {
				auto const allowed = current_bank - total_input_cost + wage_credit_limit;
				if(total_wage_bill > allowed)
					total_wage_bill = std::max(0.f, allowed);
			}
			if(wage_conservation)
				wage_actual_day += double(total_wage_bill);
			if(wage_conservation_trace)
				wage_debit_day += double(total_wage_bill);
			if(seller_payout) {
				// gross sales were credited at settlement; pay inputs and wages out of that revenue
				state.world.province_set_factory_bank(pid, current_bank - total_input_cost - total_wage_bill);
			} else {
				state.world.province_set_factory_bank(pid, current_bank + total_factory_profit);
			}
			if(financed_wage) {
				if(financed_wage_bill.size() < size_t(state.world.province_size()))
					financed_wage_bill.assign(size_t(state.world.province_size()), 0.f);
				financed_wage_bill[size_t(pid.index())] = total_wage_bill;
				if(size_t(pid.index()) < factory_bank_start.size())
					factory_bank_start[size_t(pid.index())] = state.world.province_get_factory_bank(pid);
			}
		}

		{
			auto rgo_wage_bill = 0.f;
			if(!rgo_factor_income) {
				state.world.for_each_commodity([&](dcon::commodity_id c) {
					if(c == economy::money)
						return;
					rgo_wage_bill += economy::rgo_cost_wage(state, c, pid);
				});
			}
			if(wage_conservation && size_t(pid.index()) < province_wage_debit_cache.size())
				province_wage_debit_cache[size_t(pid.index())] = province_factory_wage_bill + rgo_wage_bill;
			if(seller_payout) {
				if(wage_conservation && wage_scale != 1.f)
					rgo_wage_bill *= wage_scale;
				auto current_bank = state.world.province_get_rgo_bank(pid);
				if(wage_conservation && wage_credit_bound) {
					auto const allowed = current_bank + wage_credit_limit;
					if(rgo_wage_bill > allowed)
						rgo_wage_bill = std::max(0.f, allowed);
				}
				if(wage_conservation)
					wage_actual_day += double(rgo_wage_bill);
				if(wage_conservation_trace)
					wage_debit_day += double(rgo_wage_bill);
				state.world.province_set_rgo_bank(pid, current_bank - rgo_wage_bill);
			} else {
				auto total_rgo_profit = state.world.province_get_rgo_profit(pid);
				auto current_bank = state.world.province_get_rgo_bank(pid);
				state.world.province_set_rgo_bank(pid, current_bank + total_rgo_profit);
			}
		}
	});


	if(wage_conservation) {
		double total = 0.0;
		for(auto v : province_wage_debit_cache)
			total += double(v);
		wage_debit_prev = total;
		wage_payout_scale = (seller_payout && total > 1e-9) ? float(wage_actual_day / total) : 1.f;
	}

	set_profile_point(state, "rgo/factory banks");

	pops::snapshot_income_start(state);
	pops::update_income_national_subsidy(state);


	set_profile_point(state, "pops subsidy");

	pops::update_income_non_labor(state);

	set_profile_point(state, "non labor income");

	pops::update_income_artisans(state);


	set_profile_point(state, "artisans");

	pops::update_income_wages(state);

	if(wage_conservation)
		wage_credit_prev = economy::daily_natural_wage_credit();

	set_profile_point(state, "wages");

	state.world.execute_serial_over_pop([&](auto p) {
		income_buffer.set(p, ve::max(state.world.pop_get_savings(p) + income_buffer.get(p), 0.f));
	});

	set_profile_point(state, "update income buffer");

	if(wage_conservation_trace) {
		auto const credit = economy::daily_wage_credit();
		auto const ymd = state.current_date.to_ymd(state.start_date);
		if(ymd.day == 1) {
			fprintf(stderr, "WAGELEDGER %04d-%02d-%02d credit=%.6f debit=%.6f diff=%+.6f\n",
				ymd.year, ymd.month, ymd.day, credit, wage_debit_day, credit - wage_debit_day);
			fflush(stderr);
		}
	}

	// #####################
	// # TAXES AND TARIFFS #
	// #####################


	concurrency::parallel_for(int32_t(0), int32_t(state.world.nation_size()), [&](int32_t index) {
		auto n = dcon::nation_id{ dcon::nation_id::value_base_t(index) };
		/* advance construction */
		advance_nation_private_constructions(state, n, spent_on_construction_buffer.get(n));
		if(presimulation) {
			emulate_construction_demand(state, n);
		}
	});

	collect_taxes(state, income_buffer);
	pops::finalize_income_flow(state);

	/*
	There is also a notion of "market tax"
	Consumers have to pay additional money to local traders.
	The main reason to do it is to provide markets with cash.
	But it could actually represent the fact that local companies
	exercise certain power over local population and are able
	to charge extra money above "fair" price, essentially collecting the "tax"
	*/

	province::for_each_market_province_parallel_over_market(state, [&](dcon::market_id mid, dcon::state_instance_id sid, dcon::province_id pid) {
		float total = 0.f;
		state.world.province_for_each_pop_location(pid, [&](auto location) {
			auto pop = state.world.pop_location_get_pop(location);
			auto savings = state.world.pop_get_savings(pop);
			total += savings;
			state.world.pop_set_savings(pop, savings * (1.f - economy::pops::market_tax));
		});
		auto tax = total * economy::pops::market_tax;
		auto current =state.world.market_get_pop_investments(mid);
		state.world.market_set_pop_investments(mid, current + tax);
	});


	set_profile_point(state, "taxes");

	auto collected_tariff_buffer = state.world.nation_make_vectorizable_float_buffer();
	for(auto mid : state.world.in_market) {
		auto controller = mid.get_zone_from_local_market().get_capital().get_nation_from_province_control();
		// skip if rebel controlled
		if(!controller) {
			continue;
		}
		auto old_value = collected_tariff_buffer.get(controller);
		auto collected = mid.get_tariff_collected();
		collected_tariff_buffer.set(controller, old_value + collected);
		mid.set_tariff_collected(0.f);
	};
	state.world.execute_serial_over_nation([&](auto nid) {
		auto old = state.world.nation_get_treasury(nid);
		state.world.nation_set_treasury(nid, old + collected_tariff_buffer.get(nid));
	});

	set_profile_point(state, "tariffs");

	apply_rent_to_investment(state);
	apply_household_transfer(state);

	

	rebalance_needs_weights(state);
	

	// rebalance new needs
	if(state.world.consumption_category_size() > 0) {
		state.world.execute_parallel_over_market([&](auto market) {
			state.world.for_each_consumption_category([&](auto cat_id){
				auto price_w = state.world.consumption_category_get_price_pressure(cat_id);
				auto availability_w = state.world.consumption_category_get_availability_pressure(cat_id);
				auto base_w = state.world.consumption_category_get_base_pressure(cat_id);
				auto depends_on = state.world.consumption_category_get_scale_with(cat_id);

				ve::fp_vector max_cost = {0.f};
				state.world.for_each_commodity([&](auto cid) {
					auto price = state.world.market_get_price(market, cid);
					auto consumption_weight = state.world.consumption_category_get_weights(cat_id, cid);
					//if (consumption_weight == 0.f) return;
					//total_cost = total_cost + price * consumption_weight;
					max_cost = ve::max(max_cost, price * consumption_weight);
				});
				//auto average_cost = total_cost / float(state.world.commodity_size());

				ve::fp_vector total_weight = 0.f;
				state.world.for_each_commodity([&](auto cid) {
					auto index = cid.index() + cat_id.index() * state.world.commodity_size();
					auto consumption_weight = state.world.consumption_category_get_weights(cat_id, cid);
					auto current = state.world.market_get_local_consumption_weights(market, index);
					auto price = state.world.market_get_price(market, cid);
					auto availability = state.world.market_get_expected_probability_to_buy(market, cid);
					auto change =
						base_w
						+ availability_w * availability
						+ price_w * price * consumption_weight / max_cost;
					auto next = ve::select(
						max_cost == 0.f || consumption_weight == 0.f,
						0.f,
						ve::max(0.f, current + change * state.defines.alice_need_drift_speed)
					);
#ifndef NDEBUG
					ve::apply(
						[](dcon::market_id m, float amount) {
							assert(!m || (std::isfinite(amount) && amount >= 0.f));
						}, market, next
					);
#endif
					state.world.market_set_local_consumption_weights(market, index, next);
					total_weight = total_weight + next;
				});

				state.world.for_each_commodity([&](auto cid) {
					auto index = cid.index() + cat_id.index() * state.world.commodity_size();
					auto current = state.world.market_get_local_consumption_weights(market, index);

					auto next = ve::select(total_weight == 0.f, 0.01f, current / total_weight);
#ifndef NDEBUG
					ve::apply(
						[](dcon::market_id m, float amount) {
							assert(!m || (std::isfinite(amount) && amount >= 0.f));
						}, market, next
					);
#endif
					state.world.market_set_local_consumption_weights(market, index, next);
				});
			});


			ve::fp_vector max_satisfaction_per_pound = 0.f;
			state.world.for_each_consumption_category([&](auto cat_id) {
				ve::fp_vector cost = 0.f;
				state.world.for_each_commodity([&](auto cid) {
					auto price = state.world.market_get_price(market, cid);
					auto index = cid.index() + cat_id.index() * state.world.commodity_size();
					auto current = state.world.market_get_local_consumption_weights(market, index);
					auto consumption_weight = state.world.consumption_category_get_weights(cat_id, cid);
					cost = cost + current * price * consumption_weight;
				});
				auto satisfaction = state.world.consumption_category_get_satisfaction_score(cat_id);
				max_satisfaction_per_pound = ve::max(max_satisfaction_per_pound, satisfaction / (price_properties::commodity::min + cost));
			});
#ifndef NDEBUG
			ve::apply(
				[](dcon::market_id m, float amount) {
					assert(!m || (std::isfinite(amount) && amount >= 0.f));
				}, market, max_satisfaction_per_pound
			);
#endif
			// close to max satisfaction per pound -> 1
			state.world.for_each_consumption_category([&](auto cat_id) {
				ve::fp_vector cost = 0.f;
				state.world.for_each_commodity([&](auto cid) {
					auto price = state.world.market_get_price(market, cid);
					auto index = cid.index() + cat_id.index() * state.world.commodity_size();
					auto current = state.world.market_get_local_consumption_weights(market, index);
					auto consumption_weight = state.world.consumption_category_get_weights(cat_id, cid);
					cost = cost + current * price * consumption_weight;
				});
				auto satisfaction = state.world.consumption_category_get_satisfaction_score(cat_id);
				auto satisfaction_per_pound = satisfaction / (price_properties::commodity::min + cost);
				auto true_weight = ve::min(ve::fp_vector{1.f}, satisfaction_per_pound * 1.5f / max_satisfaction_per_pound);
				state.world.for_each_commodity([&](auto cid) {
					auto price = state.world.market_get_price(market, cid);
					auto index = cid.index() + cat_id.index() * state.world.commodity_size();
					auto current = state.world.market_get_local_consumption_weights(market, index);
#ifndef NDEBUG
					ve::apply(
						[](dcon::market_id m, float amount) {
							assert(!m || (std::isfinite(amount) && amount >= 0.f));
						}, market, current* true_weight
					);
#endif
					state.world.market_set_local_consumption_weights(market, index, current * true_weight);
				});
			});
		});
	}

	set_profile_point(state, "need weights");

	sanity_check(state);

	// #################
	// # PRICE UPDATES #
	// #################

	// at this point we already know supply and demand
	// so we can update prices

	/*
	adjust prices based on global production & consumption
	*/
	state.world.execute_serial_over_market([&](auto ids) {
		//auto costs = state.world.market_get_everyday_needs_costs(ids, state.culture_definitions.laborers);
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			if(!state.world.commodity_get_money_rgo(c))
				return;
			state.world.market_set_price(ids, c, state.world.commodity_get_cost(c));
		});
	});

	set_profile_point(state, "reset prices");

	// price of labor

	// LOCAL EXPERIMENT (ALICE_EXP_LABOR_VALUE_ANCHOR=1): set the price of labour from unit labour
	// value added, labor_share * cost-valued output / employment, instead of the needs-cost anchor.
	static bool const labor_value_anchor = []() {
		auto e = std::getenv("ALICE_EXP_LABOR_VALUE_ANCHOR");
		return e && std::atoi(e) != 0;
	}();
	static float const labor_value_share = []() {
		auto e = std::getenv("ALICE_LABOR_VALUE_SHARE");
		return e ? std::clamp(float(std::atof(e)), 0.05f, 0.95f) : 0.5f;
	}();
	static ve::vectorizable_buffer<float, dcon::province_id> value_wage_buffer(uint32_t(1));
	static uint32_t value_wage_provinces = 1;
	if(labor_value_anchor) {
		if(state.world.province_size() > value_wage_provinces) {
			value_wage_buffer = state.world.province_make_vectorizable_float_buffer();
			value_wage_provinces = state.world.province_size();
		}
		state.world.for_each_province([&](dcon::province_id p) {
			double cost_out = 0.0;
			double emp = 0.0;
			for(auto fl : state.world.province_get_factory_location(p)) {
				auto fac = fl.get_factory();
				auto const ftid = state.world.factory_get_building_type(fac);
				auto const oc = state.world.factory_type_get_output(ftid);
				auto const qty = double(state.world.factory_get_output(fac));
				if(oc && qty > 0.0)
					cost_out += qty * double(state.world.commodity_get_cost(oc));
				emp += double(economy::factory_total_employment(state, fac));
			}
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(c == economy::money)
					return;
				auto const q = double(state.world.province_get_rgo_output(p, c));
				if(q > 0.0)
					cost_out += q * double(state.world.commodity_get_cost(c));
			});
			emp += double(economy::rgo_employment(state, p));
			auto const w = emp > 0.0 ? float(double(labor_value_share) * cost_out / emp) : 0.f;
			value_wage_buffer.set(p, std::isfinite(w) ? w : 0.f);
		});
	}

	concurrency::parallel_for(int32_t(0), int32_t(labor::total), [&](int32_t i) {
		province::ve_for_each_land_province(state, [&](auto ids) {
			ve::fp_vector supply = state.world.province_get_labor_supply(ids, i);
			ve::fp_vector demand = state.world.province_get_labor_demand(ids, i);
			if(reservation_wage) {
				auto participation = ve::apply([&](dcon::province_id pid) { return labor_participation(state, pid, i); }, ids);
				supply = supply * participation;
			}
			auto current_price = state.world.province_get_labor_price(ids, i);
			auto old_price = current_price;

			if(presimulation) {
				current_price = current_price + price_properties::labor::change_fast<ve::fp_vector>(current_price, supply, demand) / (1.f + 100.f * presimulation_stage);
			} else {
				current_price = current_price + price_properties::labor::change<ve::fp_vector>(current_price, supply, demand);
			}

			auto nids = state.world.province_get_nation_from_province_ownership(ids);
			auto sids = state.world.province_get_state_membership(ids);
			auto mids = state.world.state_instance_get_market_from_local_market(sids);
			auto min_wage_factor = ve_pop_min_wage_factor(state, nids);

			// labor price control

			ve::fp_vector price_control = ve::fp_vector{ 0.f };
			price_control = price_control + state.world.market_get_life_needs_costs(mids, state.culture_definitions.secondary_factory_worker) * 1.0f;
			price_control = price_control + state.world.market_get_everyday_needs_costs(mids, state.culture_definitions.secondary_factory_worker) * 1.0f;

			// we reduce min wage if unemployment is too high
			// base min wage is decided by national multipliers
			// then we apply administrative efficiency

			price_control =
				price_control
				* ve::max(0.f, state.world.province_get_labor_expected_probability_to_sell(ids, i) - 0.8f) * 5.f
				* state.world.province_get_control_ratio(ids)
				/ state.defines.alice_needs_scaling_factor
				* min_wage_factor;

			/*
			Rapid price changes are bad for simulation, instead we will slowly shift toward state mandated price
			*/

			price_control = ve::max(current_price, ve::max(price_properties::labor::min, price_control));

#ifndef NDEBUG
			ve::apply([&](auto value) { assert(std::isfinite(value)); }, current_price);
#endif
			current_price = ve::max(price_properties::labor::min, ve::min(price_control * 0.0001f + current_price * 0.9999f, price_properties::labor::max));
			if(price_income_index) {
				// same index, same day: keep the real wage unchanged when the output price level moves
				auto const pl = price_level_now.get(mids);
				auto const pl_old = price_level_prev.get(mids);
				auto const raw = pl / ve::max(pl_old, ve::fp_vector{ 0.000000001f });
				auto const ratio = ve::select(pl_old > 0.f,
					ve::max(ve::fp_vector{ 0.9f }, ve::min(ve::fp_vector{ 1.1f }, raw)),
					ve::fp_vector{ 1.f });
				current_price = current_price * ratio;
				current_price = ve::max(price_properties::labor::min, ve::min(current_price, price_properties::labor::max));
			}
#ifndef NDEBUG
			ve::apply([&](auto value) { assert(value > 0.f); }, current_price);
#endif
			if(labor_value_anchor) {
				auto const vw = value_wage_buffer.get(ids);
				current_price = ve::select(vw > 0.f, vw, current_price);
			}
			state.world.province_set_labor_price(ids, i, ve::select(nids == dcon::nation_id{}, old_price, current_price));
		});
	});

	if(price_income_index) {
		state.world.for_each_market([&](dcon::market_id m) {
			price_level_prev.set(m, price_level_now.get(m));
		});
	}

	set_profile_point(state, "update labor prices");

	if(price_regression && !presimulation) {
		// L_m = median over commodities of [ln(price) - ln(cost)], one market at a time. Scalar
		// reduction: markets < 10^3 and commodities < 10^2 per market, so this is a small loop.
		auto const mcount = static_cast<std::size_t>(state.world.market_size());
		if(price_regression_level.size() < mcount)
			price_regression_level.resize(mcount, 0.f);
		std::vector<float> samples;
		samples.reserve(static_cast<std::size_t>(state.world.commodity_size()));
		state.world.for_each_market([&](dcon::market_id m) {
			samples.clear();
			state.world.for_each_commodity([&](dcon::commodity_id c) {
				if(state.world.commodity_get_money_rgo(c))
					return;
				auto const cost = state.world.commodity_get_cost(c);
				if(!(cost > 0.f))
					return;
				auto const p = state.world.market_get_price(m, c);
				if(!(p > 0.f) || !std::isfinite(p))
					return;
				samples.push_back(std::log(std::max(p, price_properties::commodity::min)) - std::log(cost));
			});
			if(samples.empty()) {
				price_regression_level[static_cast<std::size_t>(m.index())] = 0.f;
				return;
			}
			// Upper median; exact for the odd commodity count this mod has.
			auto const mid = samples.begin() + static_cast<std::ptrdiff_t>(samples.size() / 2);
			std::nth_element(samples.begin(), mid, samples.end());
			price_regression_level[static_cast<std::size_t>(m.index())] = *mid;
		});
	}

	init_price_update_trace(state);
	char trace_price_datebuf[16] = {};
	if(trace_price_update) {
		auto const ymd = state.current_date.to_ymd(state.start_date);
		std::snprintf(trace_price_datebuf, sizeof(trace_price_datebuf), "%04d-%02d-%02d", ymd.year, ymd.month, ymd.day);
	}

	concurrency::parallel_for(uint32_t(1), total_commodities, [&](uint32_t k) {
		dcon::commodity_id cid{ dcon::commodity_id::value_base_t(k) };
		//handling gold cost separetely
		if(state.world.commodity_get_money_rgo(cid)) {
			return;
		}
		bool const trace_this_good = trace_price_update && std::find(price_decomp_goods.begin(), price_decomp_goods.end(), cid) != price_decomp_goods.end();
		std::string trace_good_name;
		if(trace_this_good)
			trace_good_name = text::produce_simple_string(state, state.world.commodity_get_name(cid));
		state.world.execute_serial_over_market([&](auto ids) {
			auto const agg_supply = state.world.market_get_aggregated_supply_history(ids, cid);
			auto const agg_demand = state.world.market_get_aggregated_demand_history(ids, cid);
			ve::fp_vector supply = agg_supply;
			ve::fp_vector demand = agg_demand;
				if(price_current_flow) {
					supply = state.world.market_get_supply(ids, cid);
					demand = state.world.market_get_demand(ids, cid);
				}
			if(price_flow_supply) {
				auto const offer = state.world.market_get_stockpile_sales(ids, cid);
				supply = ve::max(ve::fp_vector{ 0.f }, supply - offer);
			} else if(price_flow_mix) {
				auto const offer = state.world.market_get_stockpile_sales(ids, cid);
				supply = ve::max(ve::fp_vector{ 0.f }, supply - (1.f - price_flow_alpha) * offer);
			}
			auto current_price = ve_price(state, ids, cid);
			auto next_price = current_price;
				auto const balance_scale = ve::max(ve::max(supply, demand), ve::max(agg_supply, agg_demand));
			if(presimulation) {
				auto const damping = 1.f + 100.f * presimulation_stage;
					if(price_balance) {
						next_price = price_properties::common::change_log_balance<ve::fp_vector>(current_price, supply, demand, balance_scale, price_properties::commodity::speed_multiplier);
					} else if(presim_price_mode == 2) {
					next_price = price_properties::commodity::change_exp_scaled<ve::fp_vector>(current_price, supply, demand, presim_price_speed, damping);
				} else if(presim_price_mode == 1) {
					next_price = price_properties::commodity::change_exp<ve::fp_vector>(current_price, supply, demand, damping);
				} else if(presim_price_mode == 3 || presim_price_mode == 4) {
					next_price = current_price + price_properties::commodity::change<ve::fp_vector>(current_price, supply, demand);
				} else {
					next_price = current_price + price_properties::commodity::change_fast<ve::fp_vector>(current_price, supply, demand) / damping;
				}
				if(!price_balance && presim_price_mode != 2 && presim_price_mode != 4) {
					next_price = ve::select(demand <= supply, next_price * (demand + 0.000'001f) / (supply + 0.000'002f), next_price);
				}
				if(cost_plus_price && cost_plus_presim) {
					auto const target = state.world.commodity_get_cost(cid) * (1.f + cost_plus_markup);
					next_price = current_price + (target - current_price) * cost_plus_speed;
				}
			} else {
					if(price_balance) {
						next_price = price_properties::common::change_log_balance<ve::fp_vector>(current_price, supply, demand, balance_scale, price_properties::commodity::speed_multiplier);
					} else {
						next_price = current_price + price_properties::commodity::change<ve::fp_vector>(current_price, supply, demand);
					}
				if(cost_plus_price) {
					auto const target = state.world.commodity_get_cost(cid) * (1.f + cost_plus_markup);
					next_price = current_price + (target - current_price) * cost_plus_speed;
				}
				if(target_price && !cost_plus_price) {
					auto const cost = state.world.commodity_get_cost(cid);
					auto const min_price = price_properties::commodity::min;
					auto const max_price = price_properties::commodity::max;
					auto const target = ve::apply([&](dcon::market_id m, float s, float d) {
						auto const eps = 0.000001f;
						auto const flow = (d + eps) / (s + eps);
						auto const stock = state.world.market_get_stockpile(m, cid);
						auto const stock_days = stock / (d + eps);
						auto t = cost
							* std::pow(std::max(1e-6f, flow), target_price_flow_elast)
							* std::pow(target_price_stock_days / std::max(1.f, stock_days), target_price_stock_elast);
						return std::clamp(t, min_price, max_price);
					}, ids, supply, demand);
					next_price = current_price + (target - current_price) * target_price_speed;
				}
				if(price_recovery) {
					// delta from the same supply/demand ratio, recovered at unit price
					auto const unit_change = price_properties::commodity::change<ve::fp_vector>(ve::fp_vector{1.f}, supply, demand);
					auto const delta = unit_change / price_properties::commodity::speed_multiplier;
					auto const cost_scale = state.world.commodity_get_cost(cid);
					next_price = next_price + cost_scale * delta * price_recovery_speed;
				}
				if(deficit_price_recovery) {
					// LOCAL EXPERIMENT: scarcity target cost x (demand/supply), capped at 4x cost.
					// Only markets with current demand > supply are moved; surplus hubs are untouched.
					auto const cur_supply = state.world.market_get_supply(ids, cid);
					auto const cur_demand = state.world.market_get_demand(ids, cid);
					auto const cost = state.world.commodity_get_cost(cid);
					auto const flow = ve::max(ve::fp_vector{1.f}, cur_demand / ve::max(cur_supply, ve::fp_vector{0.000001f}));
					auto const target = cost * ve::min(ve::fp_vector{4.f}, flow);
					auto const mask = (cur_demand > cur_supply) && (current_price < target);
					next_price = next_price + ve::select(mask, (target - current_price) * deficit_price_recovery_speed, ve::fp_vector{0.f});
				}
			}
			if(price_regression && !presimulation) {
				// Commodity side only: the labour price block (:10741-10808) is untouched.
				// next_price is already the post-market-step value, so the correction is applied
				// multiplicatively and exactly: p' = p * exp(-kappa*u).
				auto const log_cost = std::log(std::max(state.world.commodity_get_cost(cid), price_properties::commodity::min));
				next_price = ve::apply([&](dcon::market_id m, float p) {
					auto const idx = static_cast<std::size_t>(m.index());
					auto const lvl = idx < price_regression_level.size() ? price_regression_level[idx] : 0.f;
					auto const u = std::log(std::max(p, price_properties::commodity::min)) - log_cost - lvl;
					auto const k = price_regression_kappa(u);
					return p * std::exp(-k * u);
				}, ids, next_price);
			}
			if(price_zero_flow_hold) {
				auto const no_observed_flow = (supply <= 0.f) && (demand <= 0.f);
				next_price = ve::select(no_observed_flow, current_price, next_price);
			}
#ifndef NDEBUG
			ve::apply([&](auto value) { assert(std::isfinite(value)); }, next_price);
#endif
			auto next_price_clamped = ve::min(ve::max(next_price, price_properties::commodity::min), price_properties::commodity::max);

			if(trace_this_good && price_update_file) {
				auto const current_supply = state.world.market_get_supply(ids, cid);
				auto const current_demand = state.world.market_get_demand(ids, cid);
				auto const stockpile = state.world.market_get_stockpile(ids, cid);
				auto const stockpile_sales = state.world.market_get_stockpile_sales(ids, cid);
				auto const confidence = state.world.market_get_price_confidence(ids, cid);
				auto const cost = state.world.commodity_get_cost(cid);
				ve::apply([&](dcon::market_id m, float agg_s, float agg_d, float flow_s, float flow_d,
						float cur_s, float cur_d, float stock, float stock_sales, float cp, float np,
						float npc, float conf) {
					if(!price_update_market_selected(m))
						return;
					auto const raw_fast = price_properties::commodity::change_fast<float>(cp, flow_s, flow_d);
					auto const damped_change = raw_fast / (1.f + 100.f * presimulation_stage);
					auto const ratio_mult = (flow_d <= flow_s) ? (flow_d + 0.000001f) / (flow_s + 0.000002f) : 1.f;
					auto const zone = state.world.market_get_zone_from_local_market(m);
					auto const owner = state.world.state_instance_get_nation_from_state_ownership(zone);
					auto const at_floor = npc <= price_properties::commodity::min * 1.0001f ? 1 : 0;
					std::lock_guard<std::mutex> lock(price_update_mutex);
					fprintf(price_update_file, "%s,%d,%d,%.6g,%d,%d,%s,%d,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%d,%.9g,%d\n",
						trace_price_datebuf, date_offset, presimulation ? 1 : 0, double(presimulation_stage),
						int(m.index()), int(owner.index()), trace_good_name.c_str(), int(cid.index()), double(cp), double(cost),
						double(cp / std::max(1e-12f, cost)), double(agg_s), double(agg_d), double(flow_s), double(flow_d),
						double(cur_s), double(cur_d), double(stock), double(stock_sales), double(raw_fast), double(damped_change),
						double(ratio_mult), double(np), double(npc), at_floor, double(conf), presim_price_mode);
				}, ids, agg_supply, agg_demand, supply, demand, current_supply, current_demand,
					stockpile, stockpile_sales, current_price, next_price, next_price_clamped, confidence);
			}

			auto current_confidence = state.world.market_get_price_confidence(ids, cid);
			ve::fp_vector next_confidence;
			if(target_price && !presimulation) {
				auto const target_conf = ve::apply([&](float s, float d) {
					auto const eps = 0.000001f;
					auto const flow = (d + eps) / (s + eps);
					return std::clamp(1.f - 0.5f * std::min(1.f, std::abs(std::log(std::max(1e-6f, flow)))), 0.0001f, 1.f);
				}, supply, demand);
				next_confidence = current_confidence + (target_conf - current_confidence) * 0.02f;
			} else {
				auto price_ratio = current_price / next_price_clamped;
				auto base_confidence_increase = 1.f / 365.f;
				if(presimulation) {
					base_confidence_increase = 1.f / 365.f * 3.f;
				}
				next_confidence = ve::max(ve::fp_vector{0.0001f}, ve::min(ve::fp_vector{ 1.f }, current_confidence * ve::min(price_ratio, 1.f / price_ratio) + base_confidence_increase));
			}
			if(deficit_price_recovery) {
				auto const cur_supply = state.world.market_get_supply(ids, cid);
				auto const cur_demand = state.world.market_get_demand(ids, cid);
				auto const cost = state.world.commodity_get_cost(cid);
				auto const flow_raw = (cur_demand + 0.000001f) / (cur_supply + 0.000002f);
				auto const flow = ve::max(ve::fp_vector{1.f}, flow_raw);
				auto const target = cost * ve::min(ve::fp_vector{4.f}, flow);
				auto const mask = (cur_demand > cur_supply) && (current_price < target);
				auto const target_conf = ve::apply([&](float f) {
					return std::clamp(1.f - 0.5f * std::abs(std::log(std::max(1e-6f, f))), 0.1f, 1.f);
				}, flow_raw);
				next_confidence = ve::select(mask, ve::max(next_confidence, target_conf), next_confidence);
			}
#ifndef NDEBUG
			ve::apply([&](auto value) { assert(std::isfinite(value)); }, next_confidence);
#endif
			state.world.market_set_price(ids, cid, next_price_clamped);
			state.world.market_set_price_confidence(ids, cid, next_confidence);
		});
	});

	set_profile_point(state, "update commodity prices");
	if(price_update_file)
		fflush(price_update_file);

	services::update_price(state);

	set_profile_point(state, "update services prices");


	sanity_check(state);

	/*
	if(state.cheat_data.ecodump) {
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			float states_count = 0.f;
			float total_price = 0.f;
			float total_production = 0.f;
			float total_demand = 0.f;

			state.world.for_each_market([&](auto id) {
				states_count++;
				total_price += state.world.market_get_price(id, c);
				total_production += state.world.market_get_supply(id, c);
				total_demand += state.world.market_get_demand(id, c);
			});

			state.cheat_data.prices_dump_buffer += std::to_string(total_price / states_count) + ",";
			state.cheat_data.supply_dump_buffer += std::to_string(total_production) + ",";
			state.cheat_data.demand_dump_buffer += std::to_string(total_demand) + ",";
		});

		state.cheat_data.prices_dump_buffer += "\n";
		state.cheat_data.supply_dump_buffer += "\n";
		state.cheat_data.demand_dump_buffer += "\n";
	}
	*/

	/*
	DIPLOMATIC EXPENSES
	*/

	for(auto n : state.world.in_nation) {
		// Subject money transfers
		auto rel = state.world.nation_get_overlord_as_subject(n);
		auto overlord = state.world.overlord_get_ruler(rel);

		if(overlord) {
			auto transferamt = estimate_subject_payments_paid(state, n);
			state.world.nation_set_treasury(n,state.world.nation_get_treasury(n) - transferamt);
			state.world.nation_set_treasury(overlord, state.world.nation_get_treasury(overlord) + transferamt);
		}

		for(auto uni : n.get_unilateral_relationship_as_source()) {
			if(uni.get_war_subsidies()) {
				auto sub_size = estimate_war_subsidies(state, uni.get_target(), uni.get_source());

				if(sub_size <= n.get_treasury()) {
					n.set_treasury(n.get_treasury() - sub_size);
					auto& current = uni.get_target().get_treasury();
					uni.get_target().set_treasury(current + sub_size);
				} else {
					uni.set_war_subsidies(false);

					notification::post(state, notification::message{
						[source = n.id, target = uni.get_target().id](sys::state& state, text::layout_base& contents) {
							text::add_line(state, contents, "msg_wsub_end_1", text::variable_type::x, source, text::variable_type::y, target);
						},
						"msg_wsub_end_title",
						n.id, uni.get_target().id, dcon::nation_id{},
						sys::message_base_type::war_subsidies_end,
						dcon::province_id{ }
					});
				}
			}
			if(uni.get_reparations() && state.current_date < n.get_reparations_until()) {
				auto const tax_eff = nations::tribute_efficiency(state, n);
				auto total_tax_base = n.get_total_rich_income() + n.get_total_middle_income() + n.get_total_poor_income();

				auto payout = total_tax_base * tax_eff * state.defines.reparations_tax_hit;
				auto capped_payout = std::min(n.get_treasury(), payout);
				assert(capped_payout >= 0.0f);
				n.set_treasury(n.get_treasury() - capped_payout);
				auto& current = uni.get_target().get_treasury();
				uni.get_target().set_treasury(current + capped_payout);
			}
		}
	}

	// essentially upper bound on wealth in the system
	state.inflation = 1.f;
	if(presimulation) {
		state.inflation = presimulation_stage * 0.99f + 0.01f;
	}

	sanity_check(state);

	if(!presimulation) {
		run_private_investment(state);
	}

	sanity_check(state);

	if(((state.current_date.value + 16 + (date_offset % 16)) % 16) == 0) {
		auto index = economy::most_recent_price_record_index(state, date_offset);
		concurrency::parallel_for(uint32_t(1), total_commodities, [&](uint32_t k) {
			dcon::commodity_id cid{ dcon::commodity_id::value_base_t(k) };
			auto median_price = economy::median_price_slow(state, cid);
			state.world.commodity_set_median_price(cid, median_price);
			state.world.commodity_set_price_record(cid, index, median_price);
		});
	}

	auto ymd_date = state.current_date.to_ymd(state.start_date + 365 + (date_offset % 365));
	if(((ymd_date.month % 3) == 0) && (ymd_date.day == 1)) {
		auto index = economy::most_recent_gdp_record_index(state, date_offset);
		for(auto n : state.world.in_nation) {
			n.set_gdp_record(index, economy::gdp::value_nation_adjusted(state, n));
		}
	}

	// ####################
	// # STATS COLLECTION #
	// ####################

	//write gdp and total savings to file
	if(state.cheat_data.ecodump) {
		nation_monetary_breakdown total_money {};
		state.world.for_each_nation([&](auto n){
			auto money_pools = economy::breakdown_nation_monetary_structure(state, n);
			total_money.total += money_pools.total;
			total_money.artisans += money_pools.artisans;
			total_money.bank += money_pools.bank;
			total_money.educators += money_pools.educators;
			total_money.factory += money_pools.factory;
			total_money.investment_pool += money_pools.investment_pool;
			total_money.landlords += money_pools.landlords;
			total_money.market += money_pools.market;
			total_money.nation += money_pools.nation;
			total_money.pops += money_pools.pops;
			total_money.ports += money_pools.ports;
			total_money.rgo += money_pools.rgo;
		});

		state.cheat_data.savings_buffer += std::to_string(total_money.total) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.artisans) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.bank) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.educators) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.factory) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.investment_pool) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.landlords) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.market) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.nation) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.pops) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.ports) + ";";
		state.cheat_data.savings_buffer += std::to_string(total_money.rgo) + "\n";

		/*
		float total_savings_pops[20] = { };

		for(int i = 0; i < 20; i++) {
			total_savings_pops[i] = 0.f;
		}
		state.world.for_each_pop([&](auto pop) {
			total_savings_pops[state.world.pop_get_poptype(pop).id.index()] += state.world.pop_get_savings(pop);
		});

		float total_savings_markets = 0.f;
		state.world.for_each_market([&](auto market) {
			total_savings_markets += state.world.market_get_stockpile(market, economy::money);
		});

		float total_savings_nations = 0.f;
		float total_investment_pool = 0.f;
		state.world.for_each_nation([&](auto nation) {
			total_savings_nations += state.world.nation_get_treasury(nation);
			total_investment_pool += state.world.nation_get_private_investment(nation);
		});

		if(state.cheat_data.savings_buffer.size() == 0) {
			state.world.for_each_pop_type([&](auto pop_type) {
				state.cheat_data.savings_buffer += std::to_string(total_savings_pops[pop_type.index()]);
				state.cheat_data.savings_buffer += ";";
			});
			state.cheat_data.savings_buffer += std::to_string(total_savings_markets);
			state.cheat_data.savings_buffer += ";";
			state.cheat_data.savings_buffer += std::to_string(total_savings_nations);
			state.cheat_data.savings_buffer += ";";
			state.cheat_data.savings_buffer += std::to_string(total_investment_pool);
			state.cheat_data.savings_buffer += "\n";
		}
		*/
	}

	apply_money_anchor(state);

	set_profile_point(state, "random data");

	if(trace_econ_closure && (!presimulation || trace_econ_closure_presim))
		econ_closure_day_end(state);
	if(trace_econ_shadowpay && !presimulation)
		dump_econ_shadowpay(state, state.current_date.to_ymd(state.start_date));
	if(trace_gov_cash && !presimulation)
		dump_gov_cash(state, state.current_date.to_ymd(state.start_date));

	sanity_check(state);
}

void regenerate_unsaved_values(sys::state& state) {
	state.culture_definitions.rgo_workers.clear();
	for(auto pt : state.world.in_pop_type) {
		if(pt.get_is_paid_rgo_worker())
			state.culture_definitions.rgo_workers.push_back(pt);
	}

	auto const total_commodities = state.world.commodity_size();
	for(uint32_t k = 1; k < total_commodities; ++k) {
		dcon::commodity_id cid{ dcon::commodity_id::value_base_t(k) };
		for(auto pt : state.world.in_pop_type) {
			if(pt != state.culture_definitions.slaves) {
				if(pt.get_life_needs(cid) > 0.0f)
					state.world.commodity_set_is_life_need(cid, true);
				if(pt.get_everyday_needs(cid) > 0.0f)
					state.world.commodity_set_is_everyday_need(cid, true);
				if(pt.get_luxury_needs(cid) > 0.0f)
					state.world.commodity_set_is_luxury_need(cid, true);
			}
		}
	}

	state.world.market_resize_intermediate_demand(state.world.commodity_size());

	state.world.market_resize_life_needs_costs(state.world.pop_type_size());
	state.world.market_resize_everyday_needs_costs(state.world.pop_type_size());
	state.world.market_resize_luxury_needs_costs(state.world.pop_type_size());

	state.world.market_resize_life_needs_scale(state.world.pop_type_size());
	state.world.market_resize_everyday_needs_scale(state.world.pop_type_size());
	state.world.market_resize_luxury_needs_scale(state.world.pop_type_size());

	state.world.market_resize_satisfied_ratio_of_max_life_needs(state.world.pop_type_size());
	state.world.market_resize_satisfied_ratio_of_max_everyday_needs(state.world.pop_type_size());
	state.world.market_resize_satisfied_ratio_of_max_luxury_needs(state.world.pop_type_size());
	state.world.market_resize_satisfied_ratio_of_demanded_life_needs(state.world.pop_type_size());
	state.world.market_resize_satisfied_ratio_of_demanded_everyday_needs(state.world.pop_type_size());
	state.world.market_resize_satisfied_ratio_of_demanded_luxury_needs(state.world.pop_type_size());

	state.world.nation_resize_total_stockpiles(state.world.commodity_size());

	recreate_total_government_stockpiles(state);
}

float government_consumption(sys::state& state, dcon::nation_id n, dcon::commodity_id c) {

	auto capital = state.world.nation_get_capital(n);
	auto capital_state = state.world.province_get_state_membership(capital);
	float o_adjust = 0.0f;
	// ONLY attempt to consume the goods if we control the capital state. If we do not, then we get the maximum overseas penality. This isn't ideal, but the best solution until it can be reworked
	if(state.world.state_instance_get_nation_from_state_control(capital_state) == n) {
		auto overseas_factor =
			state.defines.province_overseas_penalty *
			float(
				state.world.nation_get_owned_province_count(n)
				- state.world.nation_get_central_province_count(n)
			);
		if(overseas_factor > 0) {
			if(
				state.world.commodity_get_overseas_penalty(c)
				&& (
					state.world.commodity_get_is_available_from_start(c)
					|| state.world.nation_get_unlocked_commodities(n, c)
					)
			) {
				o_adjust = overseas_factor;
			}
		}
	}

	auto total = 0.f;

	state.world.nation_for_each_state_control_as_nation(n, [&](auto soid) {
		auto market =
			state.world.state_instance_get_market_from_local_market(
				state.world.state_control_get_state(soid)
			);
		total = total + economy::combined_government_stockpile_demand(state, market, c);
	});

	return total + o_adjust;
}

float nation_pop_consumption(sys::state& state, dcon::nation_id n, dcon::commodity_id c) {
	auto amount = 0.f;
	if(state.world.commodity_get_is_available_from_start(c) || state.world.nation_get_unlocked_commodities(n, c)) {
		state.world.nation_for_each_state_ownership(n, [&](auto soid) {
			auto si = state.world.state_ownership_get_state(soid);
			auto m = state.world.state_instance_get_market_from_local_market(si);
			state.world.for_each_pop_type([&](dcon::pop_type_id pt) {
				amount += (
						state.world.pop_type_get_life_needs(pt, c)
							* state.world.market_get_life_needs_weights(m, c)
						+ state.world.pop_type_get_everyday_needs(pt, c)
							* state.world.market_get_everyday_needs_weights(m, c)
						+ state.world.pop_type_get_luxury_needs(pt, c)
							* state.world.market_get_luxury_needs_weights(m, c)
					)
					* state.world.nation_get_demographics(n, demographics::to_key(state, pt))

					/ state.defines.alice_needs_scaling_factor;
			});
		});
	}
	return amount;
}

float nation_total_imports(sys::state& state, dcon::nation_id n) {
	float t_total = 0.0f;

	auto const total_commodities = state.world.commodity_size();

	for(uint32_t k = 1; k < total_commodities; ++k) {
		dcon::commodity_id cid{ dcon::commodity_id::value_base_t(k) };
		state.world.nation_for_each_state_ownership(n, [&](auto soid) {
			auto local_state = state.world.state_ownership_get_state(soid);
			auto market = state.world.state_instance_get_market_from_local_market(local_state);
			t_total += state.world.market_get_price(market, cid) * state.world.market_get_import(market, cid);
		});
	}

	return t_total;
}

float nation_total_exports(sys::state& state, dcon::nation_id n) {
	float t_total = 0.0f;

	auto const total_commodities = state.world.commodity_size();

	for(uint32_t k = 1; k < total_commodities; ++k) {
		dcon::commodity_id cid{ dcon::commodity_id::value_base_t(k) };
		state.world.nation_for_each_state_ownership(n, [&](auto soid) {
			auto local_state = state.world.state_ownership_get_state(soid);
			auto market = state.world.state_instance_get_market_from_local_market(local_state);
			t_total += state.world.market_get_price(market, cid) * state.world.market_get_export(market, cid);
		});
	}

	return t_total;
}

float estimate_gold_income(sys::state& state, dcon::nation_id n) {
	auto amount = 0.f;
	for(auto poid : state.world.nation_get_province_ownership_as_nation(n)) {
		auto prov = poid.get_province();
		state.world.for_each_commodity([&](dcon::commodity_id c) {
			if(state.world.commodity_get_money_rgo(c)) {
				amount +=
					state.world.province_get_rgo_output(prov, c)
					* state.world.commodity_get_cost(c);
			}
		});
	}
	return amount * state.defines.gold_to_cash_rate;
}

float estimate_tariff_import_income(sys::state& state, dcon::nation_id n) {
	float result = 0.f;
	state.world.for_each_commodity([&](dcon::commodity_id cid) {
		state.world.for_each_trade_route([&](auto route) {
			if(!economy::is_trade_route_relevant(state, route, n)) return;
			trade_and_tariff route_data = explain_trade_route_commodity(state, route, cid);
			if(route_data.target_nation == n) {
				result += route_data.tariff_target;
			}
		});
	});
	return result;
}

float estimate_tariff_export_income(sys::state& state, dcon::nation_id n) {
	float result = 0.f;
	state.world.for_each_commodity([&](dcon::commodity_id cid) {
		state.world.for_each_trade_route([&](auto route) {
			if(!economy::is_trade_route_relevant(state, route, n)) return;
			trade_and_tariff route_data = explain_trade_route_commodity(state, route, cid);
			if(route_data.origin_nation == n) {
				result += route_data.tariff_origin;
			}
		});
	});
	return result;
}

float estimate_war_subsidies_income(sys::state& state, dcon::nation_id n) {
	float total = 0.0f;

	for(auto uni : state.world.nation_get_unilateral_relationship_as_target(n)) {
		if(uni.get_war_subsidies()) {
			total += estimate_war_subsidies(state, uni.get_target(), uni.get_source());
		}
	}
	return total;
}
float estimate_reparations_income(sys::state& state, dcon::nation_id n) {
	float total = 0.0f;
	for(auto uni : state.world.nation_get_unilateral_relationship_as_target(n)) {
		if(uni.get_reparations() && state.current_date < uni.get_source().get_reparations_until()) {
			auto source = uni.get_source();
			auto const tax_eff = nations::tribute_efficiency(state, n);
			auto total_tax_base = state.world.nation_get_total_rich_income(source) +
				state.world.nation_get_total_middle_income(source) +
				state.world.nation_get_total_poor_income(source);
			auto payout = total_tax_base * tax_eff * state.defines.reparations_tax_hit;
			total += payout;
		}
	}
	return total;
}

float estimate_war_subsidies_spending(sys::state& state, dcon::nation_id n) {
	float total = 0.0f;

	for(auto uni : state.world.nation_get_unilateral_relationship_as_source(n)) {
		if(uni.get_war_subsidies()) {
			total += estimate_war_subsidies(state, uni.get_target(), uni.get_source());
		}
	}

	return total;
}

float estimate_reparations_spending(sys::state& state, dcon::nation_id n) {
	float total = 0.0f;
	if(state.current_date < state.world.nation_get_reparations_until(n)) {
		for(auto uni : state.world.nation_get_unilateral_relationship_as_source(n)) {
			if(uni.get_reparations()) {
				auto const tax_eff = nations::tribute_efficiency(state, n);
				auto total_tax_base = state.world.nation_get_total_rich_income(n) +
					state.world.nation_get_total_middle_income(n) +
					state.world.nation_get_total_poor_income(n);
				auto payout = total_tax_base * tax_eff * state.defines.reparations_tax_hit;
				total += payout;
			}
		}
	}
	return total;
}

float estimate_diplomatic_balance(sys::state& state, dcon::nation_id n) {
	float w_sub = estimate_war_subsidies_income(state, n) - estimate_war_subsidies_spending(state, n);
	float w_reps = estimate_reparations_income(state, n) - estimate_reparations_spending(state, n);
	float subject_payments = estimate_subject_payments_received(state, n) - estimate_subject_payments_paid(state, n);
	return w_sub + w_reps + subject_payments;
}
float estimate_diplomatic_income(sys::state& state, dcon::nation_id n) {
	// potential OOS in subject_payments (if parallelizing over nations while changing tax levels)
	float w_sub = estimate_war_subsidies_income(state, n);
	float w_reps = estimate_reparations_income(state, n);
	float subject_payments = estimate_subject_payments_received(state, n);
	return w_sub + w_reps + subject_payments;
}
float estimate_diplomatic_expenses(sys::state& state, dcon::nation_id n) {
	float w_sub = estimate_war_subsidies_spending(state, n);
	float w_reps = estimate_reparations_spending(state, n);
	float subject_payments = estimate_subject_payments_paid(state, n);
	return w_sub + w_reps + subject_payments;
}



float estimate_max_domestic_investment(sys::state& state, dcon::nation_id n) {
	return economy::estimate_next_budget(state, n);
}

float estimate_current_domestic_investment(sys::state& state, dcon::nation_id n) {
	return estimate_max_domestic_investment(state, n) * float(state.world.nation_get_domestic_investment_spending(n)) / 100.0f;
}

float estimate_today_land_spending(sys::state& state, dcon::nation_id n) {
	float total = 0.0f;
	uint32_t total_commodities = state.world.commodity_size();
	state.world.nation_for_each_state_control(n, [&](auto soid) {
		auto local_state = state.world.state_control_get_state(soid);
		auto market = state.world.state_instance_get_market_from_local_market(local_state);
		for(uint32_t i = 1; i < total_commodities; ++i) {
			dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };
			total +=
				state.world.market_get_army_demand(market, cid)
				* state.world.market_get_price(market, cid);
				//* state.world.market_get_actual_probability_to_buy(market, cid);
		}
	});
	return total;
}

float estimate_today_naval_spending(sys::state& state, dcon::nation_id n) {
	float total = 0.0f;
	uint32_t total_commodities = state.world.commodity_size();
	state.world.nation_for_each_state_control(n, [&](auto soid) {
		auto local_state = state.world.state_control_get_state(soid);
		auto market = state.world.state_instance_get_market_from_local_market(local_state);
		for(uint32_t i = 1; i < total_commodities; ++i) {
			dcon::commodity_id cid{ dcon::commodity_id::value_base_t(i) };
			total += state.world.market_get_navy_demand(market, cid)
				* state.world.market_get_price(market, cid);
				//* state.world.market_get_actual_probability_to_buy(market, cid);
		}
	});
	return total;
}

float estimate_war_subsidies(sys::state& state, dcon::nation_id target, dcon::nation_id source) {
	/* total-nation-tax-base x defines:WARSUBSIDIES_PERCENT */

	auto target_m_costs = (state.world.nation_get_total_rich_income(target) + state.world.nation_get_total_middle_income(target) + state.world.nation_get_total_poor_income(target)) * state.defines.warsubsidies_percent;
	auto source_m_costs = (state.world.nation_get_total_rich_income(source) + state.world.nation_get_total_middle_income(source) + state.world.nation_get_total_poor_income(source)) * state.defines.warsubsidies_percent;
	return std::min(target_m_costs, source_m_costs);
}

float estimate_subject_payments_paid(sys::state& state, dcon::nation_id n) {
	auto tax = explain_tax_income(state, n);
	auto collected_tax = tax.mid + tax.poor + tax.rich;

	auto rel = state.world.nation_get_overlord_as_subject(n);
	auto overlord = state.world.overlord_get_ruler(rel);

	if(overlord) {
		auto transferamt = collected_tax;

		if(state.world.nation_get_is_substate(n)) {
			transferamt *= state.defines.alice_substate_subject_money_transfer / 100.f;
		} else {
			transferamt *= state.defines.alice_puppet_subject_money_transfer / 100.f;
		}

		return std::max(0.f, std::min(state.world.nation_get_treasury(n), transferamt));
	}

	return 0;
}

float estimate_subject_payments_received(sys::state& state, dcon::nation_id o) {
	auto res = 0.0f;
	for(auto n : state.world.in_nation) {
		auto rel = state.world.nation_get_overlord_as_subject(n);
		auto overlord = state.world.overlord_get_ruler(rel);

		if(overlord == o) {
			auto tax = explain_tax_income(state, n);
			auto const collected_tax = tax.poor + tax.mid + tax.rich;
			auto transferamt = collected_tax;

			if(state.world.nation_get_is_substate(n)) {
				transferamt *= state.defines.alice_substate_subject_money_transfer / 100.f;
			} else {
				transferamt *= state.defines.alice_puppet_subject_money_transfer / 100.f;
			}

			res += transferamt;
		}
	}

	return res;
}

construction_status province_building_construction(sys::state& state, dcon::province_id p, province_building_type t) {
	assert(0 <= int32_t(t) && int32_t(t) < int32_t(economy::max_building_types));
	for(auto pb_con : state.world.province_get_province_building_construction(p)) {
		if(pb_con.get_type() == uint8_t(t)) {
			float modifier = construction_build_cost_multiplier(state, pb_con);
			float total = 0.0f;
			float purchased = 0.0f;
			for(uint32_t i = 0; i < commodity_set::set_size; ++i) {
				auto current = pb_con.get_purchased_goods()[i];
				auto required = state.economy_definitions.building_definitions[int32_t(t)].cost.commodity_amounts[i]
					* modifier;

				total += required;
				purchased += std::min(current, required);
			}
			return construction_status{ total > 0.0f ? purchased / total : 0.0f, true };
		}
	}
	return construction_status{ 0.0f, false };
}

construction_status factory_upgrade(sys::state& state, dcon::factory_id f) {
	auto in_prov = state.world.factory_get_province_from_factory_location(f);
	auto fac_type = state.world.factory_get_building_type(f);

	for(auto st_con : state.world.province_get_factory_construction(in_prov)) {
		if(st_con.get_type() == fac_type) {
			float modifier = factory_build_cost_multiplier(state, st_con.get_nation(), st_con.get_province(), st_con.get_is_pop_project());
			float total = 0.0f;
			float purchased = 0.0f;
			auto& goods = state.world.factory_type_get_construction_costs(fac_type);
			for(uint32_t i = 0; i < commodity_set::set_size; ++i) {
				total += goods.commodity_amounts[i] * modifier;
				purchased += st_con.get_purchased_goods()[i];
			}
			return construction_status{ total > 0.0f ? purchased / total : 0.0f, true };
		}
	}

	return construction_status{ 0.0f, false };
}


void add_factory_level_to_province(sys::state& state, dcon::province_id p, dcon::factory_type_id t) {
	float base_size = float(state.world.factory_type_get_base_workforce(t));

	// addition of factory level also represents construction of a small factory town or factory-adjacent housing

	auto town_size = state.world.province_get_advanced_province_building_max_private_size(p, advanced_province_buildings::list::local_cities_and_towns);
	state.world.province_set_advanced_province_building_max_private_size(p, advanced_province_buildings::list::local_cities_and_towns, town_size + base_size * 0.1f);

	// Since construction may be queued together with refit, check if there is factory to add level to
	for(auto f : state.world.province_get_factory_location(p)) {
		auto fac = f.get_factory();
		auto fac_type = fac.get_building_type();
		if(f.get_factory().get_building_type() == t) {
			f.get_factory().set_size(f.get_factory().get_size() + fac_type.get_base_workforce());
			return;
		}
	}

	// Only then create new factory
	auto new_fac = fatten(state.world, state.world.create_factory());
	new_fac.set_building_type(t);
	new_fac.set_size(base_size);
	new_fac.set_unqualified_employment(base_size * 0.1f);
	new_fac.set_primary_employment(0.f);
	new_fac.set_secondary_employment(0.f);
	auto n = state.world.province_get_nation_from_province_ownership(p);
	auto output =  state.world.factory_type_get_output(t);
	auto national_t = state.world.nation_get_factory_goods_throughput(n, output);
	auto nationnal_fac_t = state.world.nation_get_modifier_values(n, sys::national_mod_offsets::factory_throughput);
	new_fac.set_technology_scale(0.05f + std::max(0.f, national_t) + std::max(0.f, nationnal_fac_t));
	state.world.try_create_factory_location(new_fac, p);
	set_initial_factory_values(state, new_fac);
}

void change_factory_type_in_province(sys::state& state, dcon::province_id p, dcon::factory_type_id t, dcon::factory_type_id refit_target) {
	assert(refit_target);
	dcon::factory_id factory_target;

	// Find factory in question
	for(auto f : state.world.province_get_factory_location(p)) {
		if(f.get_factory().get_building_type() == t) {
			factory_target = f.get_factory();
		}
	}

	// Find existing factories to sum
	for(auto f : state.world.province_get_factory_location(p))
		if(f.get_factory().get_building_type() == refit_target) {
			auto factory_size_1 = f.get_factory().get_size();
			auto factory_size_2 = state.world.factory_get_size(factory_target);
			f.get_factory().set_size(factory_size_1 + factory_size_2);

			state.world.delete_factory(factory_target);
			return;
		}

	// Change type of the given factory
	for(auto f : state.world.province_get_factory_location(p)) {
		if(f.get_factory().get_building_type() == t) {
			f.get_factory().set_building_type(refit_target);
			return;
		}
	}
}

// This is used specifically in AI calculations, and omits subject income calculation because that requires iterating over all subjects and calculating their tax income seperately, will will cause OOS when parallelized over nations in ai::update_budget
float estimate_daily_income_ai(sys::state& state, dcon::nation_id n) {
	auto tax = explain_tax_income(state, n);
	auto tariff = estimate_tariff_export_income(state, n) + estimate_tariff_import_income(state, n);
	auto gold = estimate_gold_income(state, n);
	auto diplomacy = estimate_war_subsidies_income(state, n) + estimate_reparations_income(state, n);
	return tax.mid + tax.poor + tax.rich + tariff + gold + diplomacy;
}

/* TODO -
 * This should return what we think the income will be next day, and as a result wont account for any unprecedented actions
 * return value is passed directly into text::fp_currency{} without adulteration.
 */
float estimate_daily_income(sys::state& state, dcon::nation_id n) {
	auto tax = explain_tax_income(state, n);
	auto tariff = estimate_tariff_export_income(state, n) + estimate_tariff_import_income(state, n);
	auto gold = estimate_gold_income(state, n);
	auto diplomacy = estimate_diplomatic_income(state, n);
	return tax.mid + tax.poor + tax.rich + tariff + gold + diplomacy;
}

void try_add_factory_to_state(sys::state& state, dcon::state_instance_id s, dcon::factory_type_id t) {
	auto province = state.world.state_instance_get_capital(s);

	if(state.world.factory_type_get_is_coastal(t)) {
		if(!state.world.province_get_port_to(province))
			return; // requires coast to build coastal factory
	}

	auto existing_constructions = state.world.province_get_factory_construction(province);
	int32_t num_factories = 0;
	for(auto prj : existing_constructions) {
		if(!prj.get_is_upgrade())
			++num_factories;
		if(prj.get_type() == t)
			return; // can't duplicate type
	}

	// is there an upgrade target ?
	for(auto f : state.world.province_get_factory_location(province)) {
		++num_factories;
		if(f.get_factory().get_building_type() == t)
			return; // can't build another of this type
	}

	// do not limit it here because it feels bad to get factory reward from event not appearing at all

	add_factory_level_to_province(state, province, t);
}

command::budget_settings_data budget_minimums(sys::state& state, dcon::nation_id n) {
	command::budget_settings_data result{
		.education_spending = 0,
		.military_spending = 0,
		.administrative_spending = 0,
		.social_spending = 0,
		.land_spending = 0,
		.naval_spending = 0,
		.construction_spending = 0,
		.stockpile_spending = 0,
		.poor_tax = 0,
		.middle_tax = 0,
		.rich_tax = 0,
		.tariffs_import = 0,
		.tariffs_export = 0,
		.domestic_investment = 0,
		.overseas = 0,
		.subsidies = 0
	};
	{
		auto min_tariff = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_tariff));
		result.tariffs_import = int8_t(std::clamp(min_tariff, 0, 100));
		result.tariffs_export = int8_t(std::clamp(min_tariff, 0, 100));
	}
	{
		auto min_tax = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_tax));
		result.poor_tax = int8_t(std::clamp(min_tax, 0, 100));
		result.middle_tax = int8_t(std::clamp(min_tax, 0, 100));
		result.rich_tax = int8_t(std::clamp(min_tax, 0, 100));
	}
	{
		auto min_spend = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_military_spending));
		result.military_spending = int8_t(std::clamp(min_spend, 0, 100));
	}
	{
		auto min_spend = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_social_spending));
		result.social_spending = int8_t(std::clamp(min_spend, 0, 100));
	}
	{
		auto min_spend = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_domestic_investment));
		result.domestic_investment = int8_t(std::clamp(min_spend, 0, 100));
	}
	{
		auto min_spend = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_land_upkeep));
		result.land_spending = int8_t(std::clamp(min_spend, 0, 100));
	}
	return result;
}
command::budget_settings_data budget_maximums(sys::state& state, dcon::nation_id n) {
	command::budget_settings_data result{
		.education_spending = 100,
		.military_spending = 100,
		.administrative_spending = 100,
		.social_spending = 100,
		.land_spending = 100,
		.naval_spending = 100,
		.construction_spending = 100,
		.stockpile_spending = 100,
		.poor_tax = 100,
		.middle_tax = 100,
		.rich_tax = 100,
		.tariffs_import = 100,
		.tariffs_export = 100,
		.domestic_investment = 100,
		.overseas = 100,
		.subsidies = 100
	};

	{
		auto min_tariff = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_tariff));
		auto max_tariff = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::max_tariff));
		max_tariff = std::max(min_tariff, max_tariff);

		result.tariffs_import = int8_t(std::clamp(max_tariff, 0, 100));
		result.tariffs_export = int8_t(std::clamp(max_tariff, 0, 100));
	}
	{
		auto min_tax = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_tax));
		auto max_tax = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::max_tax));
		if(max_tax <= 0)
			max_tax = 100;
		max_tax = std::max(min_tax, max_tax);

		result.poor_tax = int8_t(std::clamp(max_tax, 0, 100));
		result.middle_tax = int8_t(std::clamp(max_tax, 0, 100));
		result.rich_tax = int8_t(std::clamp(max_tax, 0, 100));
	}
	{
		auto min_spend =
			int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_military_spending));
		auto max_spend =
			int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::max_military_spending));
		if(max_spend <= 0)
			max_spend = 100;
		max_spend = std::max(min_spend, max_spend);

		result.military_spending = int8_t(std::clamp(max_spend, 0, 100));
	}
	{
		auto min_spend = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_social_spending));
		auto max_spend = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::max_social_spending));
		if(max_spend <= 0)
			max_spend = 100;
		max_spend = std::max(min_spend, max_spend);

		result.social_spending = int8_t(std::clamp(max_spend, 0, 100));
	}
	{
		auto min_spend = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::min_domestic_investment));
		auto max_spend = int32_t(100.0f * state.world.nation_get_modifier_values(n, sys::national_mod_offsets::max_domestic_investment));
		if(max_spend <= 0)
			max_spend = 100;
		max_spend = std::max(min_spend, max_spend);

		result.domestic_investment = int8_t(std::clamp(max_spend, 0, 100));
	}
	return result;
}
void bound_budget_settings(sys::state& state, dcon::nation_id n) {
	auto maximums = budget_maximums(state, n);
	auto minimums = budget_minimums(state, n);
	{

		{
			auto tariff = state.world.nation_get_tariffs_import(n);
			state.world.nation_set_tariffs_import(n, int8_t(std::clamp(tariff, minimums.tariffs_import, maximums.tariffs_import)));
		}

		{
			auto tariff = state.world.nation_get_tariffs_export(n);
			state.world.nation_set_tariffs_export(n,  int8_t(std::clamp(tariff, minimums.tariffs_export, maximums.tariffs_export)));
		}
	}
	{

		auto ptax = state.world.nation_get_poor_tax(n);
		state.world.nation_set_poor_tax(n, int8_t(std::clamp(ptax, minimums.poor_tax, maximums.poor_tax)));
		auto mtax = state.world.nation_get_middle_tax(n);
		state.world.nation_set_middle_tax(n, int8_t(std::clamp(mtax, minimums.middle_tax, maximums.rich_tax)));
		auto rtax = state.world.nation_get_rich_tax(n);
		state.world.nation_set_rich_tax(n, int8_t(std::clamp(rtax, minimums.rich_tax, maximums.rich_tax)));
	}
	{
		auto v = state.world.nation_get_military_spending(n);
		state.world.nation_set_military_spending(n, int8_t(std::clamp(v, minimums.military_spending, maximums.military_spending)));
	}
	{
		auto v = state.world.nation_get_social_spending(n);
		state.world.nation_set_social_spending(n, int8_t(std::clamp(v, minimums.social_spending, maximums.social_spending)));
	}
	{
		auto v = state.world.nation_get_domestic_investment_spending(n);
		state.world.nation_set_domestic_investment_spending(n, int8_t(std::clamp(v, minimums.domestic_investment, maximums.domestic_investment)));
	}
	{
		auto v = state.world.nation_get_land_spending(n);
		state.world.nation_set_land_spending(n, int8_t(std::clamp(v, minimums.land_spending, maximums.land_spending)));
	}
	{
		auto v = state.world.nation_get_administrative_spending(n);
		state.world.nation_set_administrative_spending(n, int8_t(std::clamp(v, minimums.administrative_spending, maximums.administrative_spending)));
	}
	{
		auto v = state.world.nation_get_construction_spending(n);
		state.world.nation_set_construction_spending(n, int8_t(std::clamp(v, minimums.construction_spending, maximums.construction_spending)));
	}
	{
		auto v = state.world.nation_get_education_spending(n);
		state.world.nation_set_education_spending(n, int8_t(std::clamp(v, minimums.education_spending, maximums.education_spending)));
	}
	{
		auto v = state.world.nation_get_naval_spending(n);
		state.world.nation_set_naval_spending(n, int8_t(std::clamp(v, minimums.naval_spending, maximums.naval_spending)));
	}
	{
		auto v = state.world.nation_get_subsidies_spending(n);
		state.world.nation_set_subsidies_spending(n, int8_t(std::clamp(v, minimums.subsidies, maximums.subsidies)));
	}
	{
		auto v = state.world.nation_get_stockpile_spending(n);
		state.world.nation_set_stockpile_spending(n, int8_t(std::clamp(v, minimums.stockpile_spending, maximums.stockpile_spending)));
	}
	{
		auto v = state.world.nation_get_overseas_spending(n);
		state.world.nation_set_overseas_spending(n, int8_t(std::clamp(v, minimums.overseas, maximums.overseas)));
	}
}

void prune_factories(sys::state& state) {
	for(auto pid : state.world.in_province) {
		auto owner = pid.get_nation_from_province_ownership();
		auto rules = owner.get_combined_issue_rules();

		if(owner.get_is_player_controlled() && (rules & issue_rule::destroy_factory) != 0) // not for players who can manually destroy
			continue;

		dcon::factory_id deletion_choice;
		int32_t factory_count = 0;

		for(auto f : state.world.province_get_factory_location(pid)) {
			++factory_count;
			auto desired_employment = factory_total_desired_employment(state, f.get_factory());
			bool unprofitable = f.get_factory().get_unprofitable();
			if(
				(desired_employment < 50.f && unprofitable)
				&&
				(!deletion_choice || state.world.factory_get_size(deletion_choice) > f.get_factory().get_size())
			) {
				deletion_choice = f.get_factory();
			}
		}

		// aggressive pruning
		// to help building more healthy economy instead of 1 profitable giant factory with 6 small 0 scale factories
		if(deletion_choice) {
			auto production_type = state.world.factory_get_building_type(deletion_choice);
			state.world.delete_factory(deletion_choice);

			for(auto proj : pid.get_factory_construction()) {
				if(proj.get_type() == production_type) {
					state.world.delete_factory_construction(proj);
					break;
				}
			}
		}
	}
}

dcon::modifier_id get_province_selector_modifier(sys::state& state) {
	return state.economy_definitions.selector_modifier;
}

dcon::modifier_id get_province_immigrator_modifier(sys::state& state) {
	return state.economy_definitions.immigrator_modifier;
}

void go_bankrupt(sys::state& state, dcon::nation_id n) {
	auto& debt = state.world.nation_get_local_loan(n);

	/*
	 If a nation cannot pay and the amount it owes is less than define:SMALL_DEBT_LIMIT, the nation it owes money to gets an on_debtor_default_small event (with the nation defaulting in the from slot). Otherwise, the event is pulled from on_debtor_default. The nation then goes bankrupt. It receives the bad_debter modifier for define:BANKRUPCY_EXTERNAL_LOAN_YEARS years (if it goes bankrupt again within this period, creditors receive an on_debtor_default_second event). It receives the in_bankrupcy modifier for define:BANKRUPCY_DURATION days. Its prestige is reduced by a factor of define:BANKRUPCY_FACTOR, and each of its pops has their militancy increase by 2.
	*/
	auto existing_br = state.world.nation_get_bankrupt_until(n);
	if(existing_br && state.current_date < existing_br) {
		for(auto gn : state.great_nations) {
			if(gn.nation && gn.nation != n) {
				event::fire_fixed_event(state, state.national_definitions.on_debtor_default_second, trigger::to_generic(gn.nation), event::slot_type::nation, gn.nation, trigger::to_generic(n), event::slot_type::nation);
			}
		}
	} else if(debt >= -state.defines.small_debt_limit) {
		for(auto gn : state.great_nations) {
			if(gn.nation && gn.nation != n) {
				event::fire_fixed_event(state, state.national_definitions.on_debtor_default_small, trigger::to_generic(gn.nation), event::slot_type::nation, gn.nation, trigger::to_generic(n), event::slot_type::nation);
			}
		}
	} else {
		for(auto gn : state.great_nations) {
			if(gn.nation && gn.nation != n) {
				event::fire_fixed_event(state, state.national_definitions.on_debtor_default, trigger::to_generic(gn.nation), event::slot_type::nation, gn.nation, trigger::to_generic(n), event::slot_type::nation);
			}
		}
	}

	// RESET MONEY: POTENTIAL MERGE CONFLICT WITH SNEAKBUG'S FUTURE CHANGES
	state.world.nation_set_treasury(n, 0.f);

	sys::add_modifier_to_nation(state, n, state.national_definitions.in_bankrupcy, state.current_date + int32_t(state.defines.bankrupcy_duration * 365));
	sys::add_modifier_to_nation(state, n, state.national_definitions.bad_debter, state.current_date + int32_t(state.defines.bankruptcy_external_loan_years * 365));

	state.world.nation_set_local_loan(n, 0.0f);
	state.world.nation_set_is_debt_spending(n, false);
	state.world.nation_set_bankrupt_until(n, state.current_date + int32_t(state.defines.bankrupcy_duration * 365));

	notification::post(state, notification::message{
		[n](sys::state& state, text::layout_base& contents) {
			text::add_line(state, contents, "msg_bankruptcy_1", text::variable_type::x, n);
		},
		"msg_bankruptcy_title",
		n, dcon::nation_id{}, dcon::nation_id{},
		sys::message_base_type::bankruptcy,
		dcon::province_id{ }
	});
}

float estimate_investment_pool_daily_loss(sys::state& state, dcon::nation_id n) {
	return state.world.nation_get_private_investment(n) * 0.001f;
}

// Does this commodity has any factory using potentials mechanic
// Since in vanilla there are no such factories, it will return false.
bool get_commodity_uses_potentials(sys::state& state, dcon::commodity_id c) {
	for(auto type : state.world.in_factory_type) {
		auto output = type.get_output();
		if(output == c && output.get_uses_potentials()) {
			return true;
		}
	}
	return false;
}

float calculate_province_factory_limit(sys::state& state, dcon::province_id pid, dcon::commodity_id c) {
	return state.world.province_get_factory_max_size(pid, c);
}

float calculate_state_factory_limit(sys::state& state, dcon::state_instance_id sid, dcon::commodity_id c) {
	float result = 0.f;
	province::for_each_province_in_state_instance(state, sid, [&](dcon::province_id pid) {
		result += calculate_province_factory_limit(state, pid, c);
	});
	return result;
}

float calculate_nation_factory_limit(sys::state& state, dcon::nation_id nid, dcon::commodity_id c) {
	float res = 0;
	for(auto p : state.world.in_province) {
		if(p.get_nation_from_province_ownership() != nid) {
			continue;
		}

		if(p.get_factory_limit_was_set_during_scenario_creation()) {
			res += calculate_province_factory_limit(state, p, c);
		}
	}

	return res;
}

bool do_resource_potentials_allow_construction(sys::state& state, [[maybe_unused]] dcon::nation_id source, dcon::province_id location, dcon::factory_type_id type) {
	/* If mod uses Factory Province limits */
	auto output = state.world.factory_type_get_output(type);
	auto limit = economy::calculate_province_factory_limit(state, location, output);

	if(!output.get_uses_potentials()) {
		return true;
	}

	// Is there a potential for this commodity limit?
	if(limit <= 0) {
		return false;
	}

	return true;
}

bool do_resource_potentials_allow_upgrade(sys::state& state, [[maybe_unused]] dcon::nation_id source, dcon::province_id location, dcon::factory_type_id type) {
	/* If mod uses Factory Province limits */
	auto output = state.world.factory_type_get_output(type);

	if(!output.get_uses_potentials()) {
		return true;
	}

	auto limit = economy::calculate_province_factory_limit(state, location, output);

	// Will upgrade put us over the limit?
	auto existing_levels = 0.f;
	for(auto f : state.world.province_get_factory_location(location)) {
		if(f.get_factory().get_building_type() == type) {
			existing_levels += f.get_factory().get_size();
		}
		if(existing_levels + state.world.factory_type_get_base_workforce(type) > limit) {
			return false;
		}
	}

	return true;
}

void recreate_total_government_stockpiles(sys::state& state) {
	nations::parallel_for_each_existing_nation(state, [&](dcon::nation_id nation) {
		economy::for_each_commodity_no_money(state, [&](dcon::commodity_id commodity) {
			float total_stockpile = 0;
			state.world.nation_for_each_state_control(nation, [&](dcon::state_control_id sc) {
				dcon::state_instance_id state_instance = state.world.state_control_get_state(sc);
				auto market = state.world.state_instance_get_market_from_local_market(state_instance);
				total_stockpile += state.world.market_get_government_stockpile(market, commodity);
			});
			state.world.nation_set_total_stockpiles(nation, commodity, total_stockpile);
		});
	});
}

bool do_resource_potentials_allow_refit(sys::state& state, [[maybe_unused]] dcon::nation_id source, dcon::province_id location, dcon::factory_type_id from, dcon::factory_type_id refit_target) {
	/* If mod uses Factory Province limits */
	auto output = state.world.factory_type_get_output(from);
	auto limit = economy::calculate_province_factory_limit(state, location, output);

	if(!output.get_uses_potentials()) {
		return true;
	}

	auto refit_levels = 0.f;
	// How many levels changed factory has
	for(auto f : state.world.province_get_factory_location(location)) {
		if(f.get_factory().get_building_type() == from) {
			refit_levels = f.get_factory().get_size();
		}
	}
	// Will that put us over the limit?
	auto existing_levels = 0.f;
	for(auto f : state.world.province_get_factory_location(location)) {
		if(f.get_factory().get_building_type() == refit_target) {
			existing_levels += f.get_factory().get_size();
		}
		if(existing_levels + refit_levels > limit) {
			return false;
		}
	}

	return true;
}

} // namespace economy

namespace economy {
float wage_credit_payout_scale() {
	return wage_payout_scale;
}
}
