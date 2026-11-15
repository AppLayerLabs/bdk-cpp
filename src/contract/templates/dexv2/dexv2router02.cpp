/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include <sys/types.h>

#include "dexv2router02.h"
#include "dexv2factory.h"
#include "dexv2pair.h"

#include "../nativewrapper.h"

#include "../../../utils/strconv.h"

DEXV2Router02::DEXV2Router02(const Address &address, const DB& db
) : DynamicContract(address, db), factory_(this), wrappedNative_(this)
{
  this->factory_ = Address(db.get(StrConv::stringToBytes("factory_"), this->getDBPrefix()));
  this->wrappedNative_ = Address(db.get(StrConv::stringToBytes("wrappedNative_"), this->getDBPrefix()));

  this->factory_.commit();
  this->wrappedNative_.commit();

  this->registerContractFunctions();

  this->factory_.enableRegister();
  this->wrappedNative_.enableRegister();
}

DEXV2Router02::DEXV2Router02(
  const Address& factory, const Address& nativeWrapper,
  const Address &address, const Address &creator, const uint64_t &chainId
) : DynamicContract("DEXV2Router02", address, creator, chainId),
  factory_(this), wrappedNative_(this)
{
  this->factory_ = factory;
  this->wrappedNative_ = nativeWrapper;

  this->factory_.commit();
  this->wrappedNative_.commit();

  this->registerContractFunctions();

  this->factory_.enableRegister();
  this->wrappedNative_.enableRegister();
}

DEXV2Router02::~DEXV2Router02() {};

void DEXV2Router02::receive(const evmc_message& msg) {
  // can only receive from wrapped token
  if (View<Address>(msg.sender) != this->wrappedNative_.get()) {
    throw DynamicException("DEXV2Router02::receive: Only wrapped native token can call receive!");
  }
  return;
}


void DEXV2Router02::registerContractFunctions() {
  registerContract();
  this->registerMemberFunctions(
    std::make_tuple("factory", &DEXV2Router02::factory, FunctionTypes::View, this),
    std::make_tuple("wrappedNative", &DEXV2Router02::wrappedNative, FunctionTypes::View, this),
    std::make_tuple("addLiquidity", &DEXV2Router02::addLiquidity, FunctionTypes::NonPayable, this),
    std::make_tuple("addLiquidityNative", &DEXV2Router02::addLiquidityNative, FunctionTypes::Payable, this),
    std::make_tuple("removeLiquidity", &DEXV2Router02::removeLiquidity, FunctionTypes::NonPayable, this),
    std::make_tuple("removeLiquidityNative", &DEXV2Router02::removeLiquidityNative, FunctionTypes::Payable, this),
    std::make_tuple("swapExactTokensForTokens", &DEXV2Router02::swapExactTokensForTokens, FunctionTypes::NonPayable, this),
    std::make_tuple("swapTokensForExactTokens", &DEXV2Router02::swapTokensForExactTokens, FunctionTypes::NonPayable, this),
    std::make_tuple("swapExactNativeForTokens", &DEXV2Router02::swapExactNativeForTokens, FunctionTypes::Payable, this),
    std::make_tuple("swapTokensForExactNative", &DEXV2Router02::swapTokensForExactNative, FunctionTypes::Payable, this),
    std::make_tuple("swapExactTokensForNative", &DEXV2Router02::swapExactTokensForNative, FunctionTypes::Payable, this),
    std::make_tuple("swapNativeForExactTokens", &DEXV2Router02::swapNativeForExactTokens, FunctionTypes::Payable, this)
  );
}

std::pair<uint256_t, uint256_t> DEXV2Router02::_addLiquidity(
  const Address& tokenA,
  const Address& tokenB,
  const uint256_t& amountADesired,
  const uint256_t& amountBDesired,
  const uint256_t& amountAMin,
  const uint256_t& amountBMin
) {
  uint256_t amountA = 0;
  uint256_t amountB = 0;
  auto pairAddress = this->callContractViewFunction(
    this->factory_.get(), &DEXV2Factory::getPair, tokenA, tokenB
  );
  if (!pairAddress) {
    Utils::safePrint("_addLiquidity: contract doesn't exist!");
    // First liquidity: the pair is absent, so both selected amounts are the
    // desired amounts. Enforce both literal minima before creating the pair or
    // moving any token/LP value, so a rejected minimum has no factory effect
    // to roll back.
    if (amountADesired < amountAMin) throw DynamicException(
      "DEXV2Router02::_addLiquidity: INSUFFICIENT_A_AMOUNT"
    );
    if (amountBDesired < amountBMin) throw DynamicException(
      "DEXV2Router02::_addLiquidity: INSUFFICIENT_B_AMOUNT"
    );
    pairAddress = this->callContractFunction(
      this->factory_.get(), &DEXV2Factory::createPair, tokenA, tokenB
    );
  } else {
    Utils::safePrint("_addLiquidity: contract exists!");
  }
  // Read reserves through the library so they are mapped to the caller's
  // tokenA/tokenB order instead of the pair's canonical token0/token1 order.
  const auto [reserveA, reserveB] = DEXV2Library::getReserves(
    this->host_, this->factory_.get(), tokenA, tokenB
  );
  if (reserveA == 0 && reserveB == 0) {
    // First liquidity: both selected amounts are the desired amounts, so both
    // literal minima must be enforced before any token transfer or LP mint.
    if (amountADesired < amountAMin) throw DynamicException(
      "DEXV2Router02::_addLiquidity: INSUFFICIENT_A_AMOUNT"
    );
    if (amountBDesired < amountBMin) throw DynamicException(
      "DEXV2Router02::_addLiquidity: INSUFFICIENT_B_AMOUNT"
    );
    amountA = amountADesired;
    amountB = amountBDesired;
  } else {
    uint256_t amountBoptimal = DEXV2Library::quote(amountADesired, reserveA, reserveB);
    if (amountBoptimal <= amountBDesired) {
      if (amountADesired < amountAMin) throw DynamicException(
        "DEXV2Router02::_addLiquidity: INSUFFICIENT_A_AMOUNT"
      );
      if (amountBoptimal < amountBMin) throw DynamicException(
        "DEXV2Router02::_addLiquidity: INSUFFICIENT_B_AMOUNT"
      );
      amountA = amountADesired;
      amountB = amountBoptimal;
    } else {
      uint256_t amountAoptimal = DEXV2Library::quote(amountBDesired, reserveB, reserveA);
      if (amountAoptimal > amountADesired || amountAoptimal < amountAMin) {
        throw DynamicException("DEXV2Router02::_addLiquidity: INSUFFICIENT_A_AMOUNT");
      }
      if (amountBDesired < amountBMin) throw DynamicException(
        "DEXV2Router02::_addLiquidity: INSUFFICIENT_B_AMOUNT"
      );
      amountA = amountAoptimal;
      amountB = amountBDesired;
    }
  }
  return {amountA, amountB};
}

void DEXV2Router02::_swap(
  const std::vector<uint256_t>& amounts, const std::vector<Address>& path, const Address& _to
) {
  for (size_t i = 0; i < path.size() - 1; i++) {
    auto input = path[i];
    auto output = path[i + 1];
    auto pairAddress = this->callContractViewFunction(
      this->factory_.get(), &DEXV2Factory::getPair, input, output
    );
    if (!pairAddress) throw DynamicException("DEXV2Router02::_swap: PAIR_NOT_FOUND");
    auto token0 = DEXV2Library::sortTokens(input, output).first;
    uint256_t amountOut = amounts[i + 1];
    uint256_t amount0Out;
    uint256_t amount1Out;
    if (input == token0) {
      amount0Out = uint256_t(0);
      amount1Out = amountOut;
    } else {
      amount0Out = amountOut;
      amount1Out = uint256_t(0);
    }
    auto to = (i < path.size() - 2) ? this->callContractViewFunction(
      this->factory_.get(), &DEXV2Factory::getPair, output, path[i + 2]
    ) : _to;
    this->callContractFunction(
      pairAddress, &DEXV2Pair::swap, amount0Out, amount1Out, to
    );
  }
}

void DEXV2Router02::_safeTransferFromChecked(
  const Address& token, const Address& from, const Address& to, const uint256_t& value
) {
  // Settlement invariant on both sides of the leg: `from` must actually be
  // debited exactly `value` AND `to` must actually be credited exactly `value`.
  // A token that reports success while moving less (or nothing), or that takes
  // a sender-side fee, is rejected instead of being treated as paid.
  const uint256_t fromBefore = this->callContractViewFunction(
    token, &ERC20::balanceOf, from
  );
  const uint256_t toBefore = this->callContractViewFunction(
    token, &ERC20::balanceOf, to
  );
  this->callContractFunctionChecked(token, &ERC20::transferFrom, from, to, value);
  const uint256_t fromAfter = this->callContractViewFunction(
    token, &ERC20::balanceOf, from
  );
  const uint256_t toAfter = this->callContractViewFunction(
    token, &ERC20::balanceOf, to
  );
  if (fromAfter > fromBefore || fromBefore - fromAfter != value) {
    throw DynamicException("DEXV2Router02: SHORT_TRANSFER");
  }
  if (toAfter < toBefore || toAfter - toBefore != value) {
    throw DynamicException("DEXV2Router02: SHORT_TRANSFER");
  }
}

void DEXV2Router02::_safeTransferChecked(
  const Address& token, const Address& to, const uint256_t& value
) {
  // Settlement invariant on both sides of the leg: the router's own balance
  // must decrease by exactly the requested amount AND the recipient must gain
  // exactly that amount before the leg is accepted.
  const uint256_t routerBefore = this->callContractViewFunction(
    token, &ERC20::balanceOf, this->getContractAddress()
  );
  const uint256_t toBefore = this->callContractViewFunction(
    token, &ERC20::balanceOf, to
  );
  this->callContractFunctionChecked(token, &ERC20::transfer, to, value);
  const uint256_t routerAfter = this->callContractViewFunction(
    token, &ERC20::balanceOf, this->getContractAddress()
  );
  const uint256_t toAfter = this->callContractViewFunction(
    token, &ERC20::balanceOf, to
  );
  if (routerAfter > routerBefore || routerBefore - routerAfter != value) {
    throw DynamicException("DEXV2Router02: SHORT_TRANSFER");
  }
  if (toAfter < toBefore || toAfter - toBefore != value) {
    throw DynamicException("DEXV2Router02: SHORT_TRANSFER");
  }
}

void DEXV2Router02::_depositNativeChecked(const uint256_t& amount) {
  const Address wrapped = this->wrappedNative_.get();
  const uint256_t balanceBefore = this->callContractViewFunction(
    wrapped, &ERC20::balanceOf, this->getContractAddress()
  );
  this->callContractFunction(amount, wrapped, &NativeWrapper::deposit);
  const uint256_t balanceAfter = this->callContractViewFunction(
    wrapped, &ERC20::balanceOf, this->getContractAddress()
  );
  if (balanceAfter < balanceBefore || balanceAfter - balanceBefore != amount) {
    throw DynamicException("DEXV2Router02: SHORT_TRANSFER");
  }
}

void DEXV2Router02::_withdrawNativeChecked(const uint256_t& amount) {
  const Address wrapped = this->wrappedNative_.get();
  const uint256_t balanceBefore = this->callContractViewFunction(
    wrapped, &ERC20::balanceOf, this->getContractAddress()
  );
  this->callContractFunction(wrapped, &NativeWrapper::withdraw, amount);
  const uint256_t balanceAfter = this->callContractViewFunction(
    wrapped, &ERC20::balanceOf, this->getContractAddress()
  );
  if (balanceAfter > balanceBefore || balanceBefore - balanceAfter != amount) {
    throw DynamicException("DEXV2Router02: SHORT_TRANSFER");
  }
}

void DEXV2Router02::_sendNativeChecked(const Address& to, const uint256_t& value) {
  // Settlement invariant on both sides of the native leg: the router must be
  // debited exactly `value` AND `to` must be credited exactly `value`. An EVM
  // recipient whose receive/fallback forwards or swallows the value would
  // otherwise make `sendTokens` report success while the intended recipient
  // gains nothing, so it is rejected here instead.
  const uint256_t routerBefore = this->getBalance(this->getContractAddress());
  const uint256_t toBefore = this->getBalance(to);
  this->sendTokens(to, value);
  const uint256_t routerAfter = this->getBalance(this->getContractAddress());
  const uint256_t toAfter = this->getBalance(to);
  if (routerAfter > routerBefore || routerBefore - routerAfter != value) {
    throw DynamicException("DEXV2Router02: SHORT_TRANSFER");
  }
  if (toAfter < toBefore || toAfter - toBefore != value) {
    throw DynamicException("DEXV2Router02: SHORT_TRANSFER");
  }
}

bool DEXV2Router02::ensure(const uint256_t& deadline) const {
  if (deadline < ContractGlobals::getBlockTimestamp()) {
    throw DynamicException("DEXV2Router02::ensure: EXPIRED");
  }
  return true;
}

Address DEXV2Router02::factory() const { return this->factory_.get(); }

Address DEXV2Router02::wrappedNative() const { return this->wrappedNative_.get(); }

std::tuple<uint256_t, uint256_t, uint256_t> DEXV2Router02::addLiquidity(
  const Address& tokenA,
  const Address& tokenB,
  const uint256_t& amountADesired,
  const uint256_t& amountBDesired,
  const uint256_t& amountAMin,
  const uint256_t& amountBMin,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  auto [amountA, amountB] = this->_addLiquidity(
    tokenA, tokenB, amountADesired, amountBDesired, amountAMin, amountBMin
  );
  auto pair = DEXV2Library::pairFor(this->host_, this->factory_.get(), tokenA, tokenB);
  this->_safeTransferFromChecked(tokenA, this->getCaller(), pair, amountA);
  this->_safeTransferFromChecked(tokenB, this->getCaller(), pair, amountB);
  auto liquidity = this->callContractFunction(pair, &DEXV2Pair::mint, to);
  return std::make_tuple(amountA, amountB, liquidity);
}

std::tuple<uint256_t, uint256_t, uint256_t> DEXV2Router02::addLiquidityNative(
  const Address& token,
  const uint256_t& amountTokenDesired,
  const uint256_t& amountTokenMin,
  const uint256_t& amountNativeMin,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  auto [amountToken, amountNative] = this->_addLiquidity(
    token, this->wrappedNative_.get(), amountTokenDesired,
    this->getValue(), amountTokenMin, amountNativeMin
  );
  auto pair = DEXV2Library::pairFor(this->host_, this->factory_.get(), token, this->wrappedNative_.get());
  this->_safeTransferFromChecked(token, this->getCaller(), pair, amountToken);
  // Refund dust native BEFORE wrapping the selected amount, so the router never
  // holds unbacked native while committing the pair leg. The refund goes
  // through the single checked native-delivery helper: a rejecting,
  // out-of-gas or value-swallowing recipient callback throws out of the helper
  // and therefore aborts the whole router call, so the token/LP
  // movement above cannot settle alone.
  if (this->getValue() > amountNative) this->_sendNativeChecked(
    this->getCaller(), this->getValue() - amountNative
  );
  this->_depositNativeChecked(amountNative);
  this->_safeTransferChecked(this->wrappedNative_.get(), pair, amountNative);
  auto liquidity = this->callContractFunction(pair, &DEXV2Pair::mint, to);
  return std::make_tuple(amountToken, amountNative, liquidity);
}

std::tuple<uint256_t, uint256_t> DEXV2Router02::removeLiquidity(
  const Address& tokenA,
  const Address& tokenB,
  const uint256_t& liquidity,
  const uint256_t& amountAMin,
  const uint256_t& amountBMin,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  auto pair = DEXV2Library::pairFor(this->host_, this->factory_.get(), tokenA, tokenB);
  this->_safeTransferFromChecked(pair, this->getCaller(), pair, liquidity);
  const auto& [amount0, amount1] = this->callContractFunction(pair, &DEXV2Pair::burn, to);
  auto amountA = tokenA == DEXV2Library::sortTokens(tokenA, tokenB).first ? amount0 : amount1;
  auto amountB = tokenA == DEXV2Library::sortTokens(tokenA, tokenB).first ? amount1 : amount0;
  if (amountA < amountAMin) throw DynamicException("DEXV2Router02::removeLiquidity: INSUFFICIENT_A_AMOUNT");
  if (amountB < amountBMin) throw DynamicException("DEXV2Router02::removeLiquidity: INSUFFICIENT_B_AMOUNT");
  return std::make_tuple(amountA, amountB);
}

std::tuple<uint256_t, uint256_t> DEXV2Router02::removeLiquidityNative(
  const Address& token,
  const uint256_t& liquidity,
  const uint256_t& amountTokenMin,
  const uint256_t& amountNativeMin,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  // This route only pays native value out. Attached value is not part of the
  // LP withdrawal and must not be retained as another caller's native budget.
  if (this->getValue() != uint256_t(0)) throw DynamicException(
    "DEXV2Router02::removeLiquidityNative: UNEXPECTED_NATIVE_VALUE"
  );
  auto [amountToken, amountNative] = this->removeLiquidity(
    token, this->wrappedNative_.get(), liquidity, amountTokenMin,
    amountNativeMin, this->getContractAddress(), deadline
  );
  this->_safeTransferChecked(token, to, amountToken);
  this->_withdrawNativeChecked(amountNative);
  // The native leg must be delivered to the caller-supplied recipient, exactly
  // like the token leg above. Paying the caller instead would misdeliver the
  // native half whenever `to != caller` and would leave the actual recipient
  // with only one side of the withdrawal. The checked helper additionally
  // requires that the recipient's measured native balance grows by exactly the
  // withdrawn amount, so a recipient that forwards or swallows the value cannot
  // make the router believe the leg succeeded.
  this->_sendNativeChecked(to, amountNative);
  return std::make_tuple(amountToken, amountNative);
}

std::vector<uint256_t> DEXV2Router02::swapExactTokensForTokens(
  const uint256_t& amountIn,
  const uint256_t& amountOutMin,
  const std::vector<Address>& path,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  auto amounts = DEXV2Library::getAmountsOut(this->host_, this->factory_.get(), amountIn, path);
  if (const auto& amountOut = amounts.back(); amountOut < amountOutMin) throw DynamicException(
    "DEXV2Router02::swapExactTokensForTokens: INSUFFICIENT_OUTPUT_AMOUNT"
  );
  auto pair = DEXV2Library::pairFor(this->host_, this->factory_.get(), path[0], path[1]);
  this->_safeTransferFromChecked(path.front(), this->getCaller(), pair, amounts[0]);
  this->_swap(amounts, path, to);
  return amounts;
}

std::vector<uint256_t> DEXV2Router02::swapTokensForExactTokens(
  const uint256_t& amountOut,
  const uint256_t& amountInMax,
  const std::vector<Address>& path,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  auto amounts = DEXV2Library::getAmountsIn(this->host_, this->factory_.get(), amountOut, path);
  auto amountIn = amounts.front();
  if (amountIn > amountInMax) throw DynamicException(
    "DEXV2Router02::swapTokensForExactTokens: EXCESSIVE_INPUT_AMOUNT"
  );
  auto pair = DEXV2Library::pairFor(this->host_, this->factory_.get(), path[0], path[1]);
  this->_safeTransferFromChecked(path.front(), this->getCaller(), pair, amountIn);
  this->_swap(amounts, path, to);
  return amounts;
}

std::vector<uint256_t> DEXV2Router02::swapExactNativeForTokens(
  const uint256_t& amountOutMin,
  const std::vector<Address>& path,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  if (path.size() < 2) throw DynamicException(
    "DEXV2Router02::swapExactNativeForTokens: INVALID_PATH"
  );
  if (path[0] != this->wrappedNative_.get()) throw DynamicException(
    "DEXV2Router02::swapExactNativeForTokens: INVALID_PATH"
  );
  auto amounts = DEXV2Library::getAmountsOut(this->host_, this->factory_.get(), this->getValue(), path);
  if (const auto& amountOut = amounts.back(); amountOut < amountOutMin) throw DynamicException(
    "DEXV2Router02::swapExactNativeForTokens: INSUFFICIENT_OUTPUT_AMOUNT"
  );
  this->_depositNativeChecked(amounts[0]);
  auto pair = DEXV2Library::pairFor(this->host_, this->factory_.get(), path[0], path[1]);
  this->_safeTransferChecked(this->wrappedNative_.get(), pair, amounts[0]);
  this->_swap(amounts, path, to);
  return amounts;
}

std::vector<uint256_t> DEXV2Router02::swapTokensForExactNative(
  const uint256_t& amountOut,
  const uint256_t& amountInMax,
  const std::vector<Address>& path,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  // The input is a token transfer, so no attached native value is consumed.
  if (this->getValue() != uint256_t(0)) throw DynamicException(
    "DEXV2Router02::swapTokensForExactNative: UNEXPECTED_NATIVE_VALUE"
  );
  if (path.size() < 2) throw DynamicException(
    "DEXV2Router02::swapTokensForExactNative: INVALID_PATH"
  );
  if (path.back() != this->wrappedNative_.get()) throw DynamicException(
    "DEXV2Router02::swapTokensForExactNative: INVALID_PATH"
  );
  auto amounts = DEXV2Library::getAmountsIn(this->host_, this->factory_.get(), amountOut, path);
  auto amountIn = amounts.front();
  if (amountIn > amountInMax) throw DynamicException(
    "DEXV2Router02::swapTokensForExactNative: EXCESSIVE_INPUT_AMOUNT"
  );
  auto pair = DEXV2Library::pairFor(this->host_, this->factory_.get(), path[0], path[1]);
  this->_safeTransferFromChecked(path.front(), this->getCaller(), pair, amountIn);
  this->_swap(amounts, path, this->getContractAddress());
  this->_withdrawNativeChecked(amountOut);
  // Deliver through the checked native helper so an EVM recipient whose
  // receive/fallback reverts, runs out of gas or swallows the value aborts the
  // whole router call instead of leaving the pair/reserve and WETH movements
  // settled without the intended native payout.
  this->_sendNativeChecked(to, amountOut);
  return amounts;
}

std::vector<uint256_t> DEXV2Router02::swapExactTokensForNative(
  const uint256_t& amountIn,
  const uint256_t& amountOutMin,
  const std::vector<Address>& path,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  // The input is a token transfer, so no attached native value is consumed.
  if (this->getValue() != uint256_t(0)) throw DynamicException(
    "DEXV2Router02::swapExactTokensForNative: UNEXPECTED_NATIVE_VALUE"
  );
  if (path.size() < 2) throw DynamicException(
    "DEXV2Router02::swapExactTokensForNative: INVALID_PATH"
  );
  if (path.back() != this->wrappedNative_.get()) throw DynamicException(
    "DEXV2Router02::swapExactTokensForNative: INVALID_PATH"
  );
  auto amounts = DEXV2Library::getAmountsOut(this->host_, this->factory_.get(), amountIn, path);
  const auto& amountOut = amounts.back();
  if (amountOut < amountOutMin) throw DynamicException(
    "DEXV2Router02::swapExactTokensForNative: INSUFFICIENT_OUTPUT_AMOUNT"
  );
  auto pair = DEXV2Library::pairFor(this->host_, this->factory_.get(), path[0], path[1]);
  this->_safeTransferFromChecked(path.front(), this->getCaller(), pair, amounts[0]);
  this->_swap(amounts, path, this->getContractAddress());
  this->_withdrawNativeChecked(amountOut);
  // Deliver through the checked native helper so an EVM recipient whose
  // receive/fallback reverts, runs out of gas or swallows the value aborts the
  // whole router call instead of leaving the pair/reserve and WETH movements
  // settled without the intended native payout.
  this->_sendNativeChecked(to, amountOut);
  return amounts;
}

std::vector<uint256_t> DEXV2Router02::swapNativeForExactTokens(
  const uint256_t& amountOut,
  const uint256_t& amountInMax,
  const std::vector<Address>& path,
  const Address& to,
  const uint256_t& deadline
) {
  this->ensure(deadline);
  if (path.size() < 2) throw DynamicException(
    "DEXV2Router02::swapNativeForExactTokens: INVALID_PATH"
  );
  if (path[0] != this->wrappedNative_.get()) throw DynamicException(
    "DEXV2Router02::swapNativeForExactTokens: INVALID_PATH"
  );
  auto amounts = DEXV2Library::getAmountsIn(this->host_, this->factory_.get(), amountOut, path);
  const auto amountIn = amounts.front();
  if (amountIn > amountInMax) throw DynamicException(
    "DEXV2Router02::swapNativeForExactTokens: EXCESSIVE_INPUT_AMOUNT"
  );
  // Only this call's attached value may fund the swap. A pre-existing router
  // balance belongs to neither this caller nor this input budget.
  if (this->getValue() < amountIn) throw DynamicException(
    "DEXV2Router02::swapNativeForExactTokens: INSUFFICIENT_NATIVE_VALUE"
  );
  // Refund unused native BEFORE wrapping the selected amount, so the router
  // never holds unbacked native while committing the swap. The refund uses the
  // single checked native-delivery helper: a rejecting, out-of-gas or
  // value-swallowing recipient callback throws out of the helper and aborts the
  // whole router call.
  if (this->getValue() > amountIn) this->_sendNativeChecked(
    this->getCaller(), this->getValue() - amountIn
  );
  this->_depositNativeChecked(amountIn);
  auto pair = DEXV2Library::pairFor(this->host_, this->factory_.get(), path[0], path[1]);
  this->_safeTransferChecked(this->wrappedNative_.get(), pair, amountIn);
  this->_swap(amounts, path, to);
  return amounts;
}

DBBatch DEXV2Router02::dump() const
{
  DBBatch dbBatch = BaseContract::dump();

  dbBatch.push_back(StrConv::stringToBytes("factory_"), this->factory_.get().view(), this->getDBPrefix());
  dbBatch.push_back(StrConv::stringToBytes("wrappedNative_"), this->wrappedNative_.get().view(), this->getDBPrefix());

  return dbBatch;
}
