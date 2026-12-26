// SPDX-License-Identifier: MIT
//
// The bn254, KZG and BLS12-381 precompiles
// with real points, through ContractHost, at the first height after activation.
//
//   [precompile-vectors]
//
// Every accepted row is checked twice: as the transaction target (exact output and
// exact gas), and from EVM code by STATICCALL, where a gas limit equal to the price
// must succeed and one unit less must fail.  Every rejected row must fail as a
// precompile failure and take all the gas it was given.
//
// Vector origins are named next to each constant.  "evmone" is the pinned evmone
// v0.24.0 source tree.  "Derived" values are not published vectors: they come from
// a separate affine-arithmetic and pairing script written for this test from the
// curve equations, which does not use BDK, evmone or blst.  The same script agrees
// with every published value used here.  No value was taken from the code under test.

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/activation.h"
#include "contract/contracthost.h"
#include "contract/costs.h"
#include "core/blockchain.h"
#include "utils/hex.h"
#include "utils/uintconv.h"

#include "../sdktestsuite.hpp"

#include <evmone/evmone.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace precompile_vectors {

constexpr int64_t kActive = ContractActivation::lastLegacyHeight + 1;
constexpr uint64_t kBudget = 3'000'000;

std::string word(uint64_t value) {
  return Hex::fromBytes(UintConv::uint256ToBytes(uint256_t(value))).get();
}

// --- bn254 --------------------------------------------------------------------
// evmone test/unittests/bn254_add_test.cpp, TEST_CASES[0].
const std::string kBnA =
  "0f25929bcb43d5a57391564615c9e70a992b10eafa4db109709649cf48c50dd2"
  "16da2f5cb6be7a0aa72c440c53c9bbdfec6c36c7d515536431b3a865468acbba";
const std::string kBnB =
  "1de49a4b0233273bba8146af82042d004f2085ec982397db0d97da17204cc286"
  "0217327ffc463919bef80cc166d09c6172639d8589799928761bcd9f22c903d4";
const std::string kBnAplusB =
  "1f4d1d80177b1377743d1901f70d7389be7f7a35a35bfd234a8aaee615b88c49"
  "018683193ae021a2f8920fed186cde5d9b1365116865281ccf884c1f28b1df8f";
// The generator (1, 2) and its double: the same file, TEST_CASES[3].
const std::string kBnG = word(1) + word(2);
const std::string kBnTwoG =
  "030644e72e131a029b85045b68181585d97816a916871ca8d3c208c16d87cfd3"
  "15ed738c0e0a7c92e7845f96b2ae9c0a68a6a449e3538fc7ff3ebf7a5a18a2c4";
// evmone test/unittests/bn254_mul_test.cpp, first two entries (from
// sedaprotocol/bn254 bn256.json). The second scalar is above the group order.
const std::string kBnMulPoint =
  "025a6f4181d2b4ea8b724290ffb40156eb0adb514c688556eb79cdea0752c2bb"
  "2eff3f31dea215f1eb86023a133a996eb6300b44da664d64251d05381bb8a02e";
const std::string kBnMulScalar =
  "183227397098d014dc2822db40c0ac2ecbc0b548b438e5469e10460b6c3e7ea3";
const std::string kBnMulResult =
  "14789d0d4a730b354403b5fac948113739e276c23e0258d8596ee72f9cd9d323"
  "0af18a63153e0ec25ff9f2951dd3fa90ed0197bfef6e2a1a62b5095b9d2b4a27";
const std::string kBnMulPoint2 =
  "070a8d6a982153cae4be29d434e8faef8a47b274a053f5a4ee2a6c9c13c31e5c"
  "031b8ce914eba3a9ffb989f9cdd5b0f01943074bf4f0f315690ec3cec6981afc";
const std::string kBnMulScalar2 =
  "30644e72e131a029b85045b68181585d97816a916871ca8d3c208c16d87cfd46";
// The https://www.evm.codes/precompiled pairing example, as kept in evmone
// test/unittests/bn254_pairing_test.cpp (evm_codes_example), in wire order: the
// imaginary coefficient of each G2 coordinate comes first (EIP-197).
const std::string kBnP1 =
  "2cf44499d5d27bb186308b7af7af02ac5bc9eeb6a3d147c186b21fb1b76e18da"
  "2c0f001f52110ccfe69108924926e45f0b0c868df0e7bde1fe16d3242dc715f6";
const std::string kBnQ1 =
  "1fb19bb476f6b9e44e2a32234da8212f61cd63919354bc06aef31e3cfaff3ebc"
  "22606845ff186793914e03e21df544c34ffe2f2f3504de8a79d9159eca2d98d9"
  "2bd368e28381e8eccb5fa81fc26cf3f048eea9abfdd85d7ed3ab3698d63e4f90"
  "2fe02e47887507adf0ff1743cbac6ba291e66f59be6bd763950bb16041a0a85e";
const std::string kBnP2 =
  "0000000000000000000000000000000000000000000000000000000000000001"
  "30644e72e131a029b85045b68181585d97816a916871ca8d3c208c16d87cfd45";
const std::string kBnQ2 =
  "1971ff0471b09fa93caaf13cbf443c1aede09cc4328f5a62aad45f40ec133eb4"
  "091058a3141822985733cbdddfed0fd8d6c104e9e9eff40bf5abfef9ab163bc7"
  "2a23af9a5ce2ba2796c1f4e453a370eb0af8c212d9dc9acd8fc02c2e907baea2"
  "23a8eb0b0996252cb548a4487da97b02422ebc0e834613f954de6c7e0afdc1fc";
// The same file, bn254_pairing: P * 17, Q, P and -16 * Q, which do not cancel.
const std::string kBnP17 =
  "22980b2e458ec77e258b19ca3a7b46181f63c6536307acae03eea236f6919eeb"
  "04eab993e2ba2cca2b08c216645e3fbcf80ae67515b2c49806c17b90c9d3cad3";
const std::string kBnQ =
  "209dd15ebff5d46c4bd888e51a93cf99a7329636c63514396b4a452003a35bf7"
  "04bf11ca01483bfa8b34b43561848d28905960114c8ac04049af4b6315a41678"
  "2bb8324af6cfc93537a2ad1a445cfd0ca2a71acd7ac41fadbf933c2a51be344d"
  "120a2a4cf30c1bf9845f20c6fe39e07ea2cce61f0c9bb048165fe5e4de877550";
const std::string kBnP =
  "1c76476f4def4bb94541d57ebba1193381ffa7aa76ada664dd31c16024c43f59"
  "3034dd2920f673e204fee2811c678745fc819b55d3e9d294e45c9b03a76aef41";
const std::string kBnQminus16 =
  "299c79589dfb51fd6925fce3a7fc15c441fdafaa24f0d09b7c443befdddde4e5"
  "14191bd65f51663a1d4ad71d8480c3c3260d598aab6ed95681f773abade7fd7a"
  "0cae1001513ae5ddf742aa6dc2f52457d9b14e17765dd74fc098ad06045d434e"
  "1d710ac19a995c6395f33be7f3dcd75e0632a006d196da6b4c9ba78708b6bb78";
// The same file, bn254_pairing_invalid_input: on the twisted curve, outside G2.
const std::string kBnQoutside =
  "1a2b1eaa7b20faae36d26eff4db6e336c34434b66eded3cc5303d51ae353f478"
  "13d841ba7ff3c6efd6870c3fea13a3ecab0423af5e4db9c5d28a6b46a05cd57b"
  "1d5224817b8714531fc77e20b975178b1b3044f4b729fa3230db03dc0088ebdb"
  "2d3e8808aa7a7fffa8f871f10df8d59c6dd725889c46e9136e01cb2465b20723";
// kBnQ1 with the two coefficients of each coordinate swapped: off the twisted curve
// (evm_codes_example_changed_order).
const std::string kBnQswapped = kBnQ1.substr(64, 64) + kBnQ1.substr(0, 64) +
                                kBnQ1.substr(192, 64) + kBnQ1.substr(128, 64);
// evmone test/unittests/bn254_from_bytes.cpp: (1, 0) is off the curve, and
// (1, p + 2) is the generator with a field value that is not reduced.
const std::string kBnOffCurve = word(1) + word(0);
const std::string kBnTooLarge =
  "0000000000000000000000000000000000000000000000000000000000000001"
  "30644e72e131a029b85045b68181585d97816a916871ca8d3c208c16d87cfd49";
// Derived: the first field value of kBnQ1 plus p.
const std::string kBnQtooLarge =
  "5015ea2758285a0e067a77d9cf29798cf94ece22fbc68693eb13aa53d37c3c03"
  "22606845ff186793914e03e21df544c34ffe2f2f3504de8a79d9159eca2d98d9"
  "2bd368e28381e8eccb5fa81fc26cf3f048eea9abfdd85d7ed3ab3698d63e4f90"
  "2fe02e47887507adf0ff1743cbac6ba291e66f59be6bd763950bb16041a0a85e";

// --- KZG ----------------------------------------------------------------------
// A mainnet blob proof (evmone test/precompiles_bench/precompiles_bench.cpp,
// point_evaluation, first input): neither the commitment nor the proof is infinity.
const std::string kKzgHash =
  "012b08a0504a63aac18383db69fe6b52fc833e3d060b87c2726c4140c909d918";
const std::string kKzgZ =
  "07dddd3c80995c2bb3012943e2036e77490b1f6ddc58ca39a4fb4f3225ae56ab";
const std::string kKzgY =
  "11dc2c4d89f777f0f5c2a51f45b73ff1538761f9cf23ed74c74472fea625ad8b";
const std::string kKzgCommitment =
  "ace1db77e25ceb316d914182e05dd810f112352e1d6ed9e47af28e2f64e22b94c411794359c2273bc10bc0390963fb1a";
const std::string kKzgProof =
  "97bb642307bfa4424c66bd90ecc0ecffd5045e492b40304df20346693db7450457e2c72588a6a2b1a16909e2ab1e6284";
// EIP-4844: FIELD_ELEMENTS_PER_BLOB and BLS_MODULUS.
const std::string kKzgResult =
  "0000000000000000000000000000000000000000000000000000000000001000"
  "73eda753299d7d483339d80809a1d80553bda402fffe5bfeffffffff00000001";
// Derived: z and y plus the group order, so the same values, not reduced.
const std::string kKzgZtooLarge =
  "7bcb848faa36d973e63b014beba5467c9cc8c370dc572638a4fb4f3125ae56ac";
const std::string kKzgYtooLarge =
  "85c9d3a0b394f53928fc7d274f5917f6a74505fccf224973c74472fda625ad8c";
// Derived: the proof plus (0, 2), a point of order 3. The pairing equation still
// holds, so only the subgroup check can reject it. x = 1 is not on the curve.
const std::string kKzgProofOutside =
  "aec298566b308bb703df885464e856f68c5b5fac5c09788f5602071fc84d28a5ea5a9667118090a6b7abbdf990b70cae";
const std::string kKzgProofOffCurve = "80" + std::string(92, '0') + "01";

// --- BLS12-381 ----------------------------------------------------------------
// evmone test/unittests/precompiles_bls_test.cpp: G1_1 (the generator), G1_2,
// G1_3 = G1_1 + G1_2 (g1_add) and [2]G1_1 (g1_mul).
const std::string kG1 =
  "0000000000000000000000000000000017f1d3a73197d7942695638c4fa9ac0fc3688c4f9774b905a14e3a3f171bac586c55e83ff97a1aeffb3af00adb22c6bb"
  "0000000000000000000000000000000008b3f481e3aaa0f1a09e30ed741d8ae4fcf5e095d5d00af600db18cb2c04b3edd03cc744a2888ae40caa232946c5e7e1";
const std::string kG1b =
  "00000000000000000000000000000000112b98340eee2777cc3c14163dea3ec97977ac3dc5c70da32e6e87578f44912e902ccef9efe28d4a78b8999dfbca9426"
  "00000000000000000000000000000000186b28d92356c4dfec4b5201ad099dbdede3781f8998ddf929b4cd7756192185ca7b8f4ef7088f813270ac3d48868a21";
const std::string kG1sum =
  "000000000000000000000000000000000a40300ce2dec9888b60690e9a41d3004fda4886854573974fab73b046d3147ba5b7a5bde85279ffede1b45b3918d82d"
  "0000000000000000000000000000000006d3d887e9f53b9ec4eb6cedf5607226754b07c01ace7834f57f3e7315faefb739e59018e22c492006190fba4a870025";
const std::string kG1two =
  "000000000000000000000000000000000572cbea904d67468808c8eb50a9450c9721db309128012543902d0ac358a62ae28f75bb8f1c7c42c39a8c5529bf0f4e"
  "00000000000000000000000000000000166a9d8cabc673a322fda673779d8e3822ba3ecb8670e461f73bb9021d5fd76a4c56d9d4cd16bd1bba86881979749d28";
// The same file: G2_1 (the generator), its negation G2_m1, the second operand and
// the result of g2_add, and [2]G2_1 (g2_mul).
const std::string kG2 =
  "00000000000000000000000000000000024aa2b2f08f0a91260805272dc51051c6e47ad4fa403b02b4510b647ae3d1770bac0326a805bbefd48056c8c121bdb8"
  "0000000000000000000000000000000013e02b6052719f607dacd3a088274f65596bd0d09920b61ab5da61bbdc7f5049334cf11213945d57e5ac7d055d042b7e"
  "000000000000000000000000000000000ce5d527727d6e118cc9cdc6da2e351aadfd9baa8cbdd3a76d429a695160d12c923ac9cc3baca289e193548608b82801"
  "000000000000000000000000000000000606c4a02ea734cc32acd2b02bc28b99cb3e287e85a763af267492ab572e99ab3f370d275cec1da1aaa9075ff05f79be";
const std::string kG2neg =
  "00000000000000000000000000000000024aa2b2f08f0a91260805272dc51051c6e47ad4fa403b02b4510b647ae3d1770bac0326a805bbefd48056c8c121bdb8"
  "0000000000000000000000000000000013e02b6052719f607dacd3a088274f65596bd0d09920b61ab5da61bbdc7f5049334cf11213945d57e5ac7d055d042b7e"
  "000000000000000000000000000000000d1b3cc2c7027888be51d9ef691d77bcb679afda66c73f17f9ee3837a55024f78c71363275a75d75d86bab79f74782aa"
  "0000000000000000000000000000000013fa4d4a0ad8b1ce186ed5061789213d993923066dddaf1040bc3ff59f825c78df74f2d75467e25e0f55f8a00fa030ed";
const std::string kG2b =
  "00000000000000000000000000000000103121a2ceaae586d240843a398967325f8eb5a93e8fea99b62b9f88d8556c80dd726a4b30e84a36eeabaf3592937f27"
  "00000000000000000000000000000000086b990f3da2aeac0a36143b7d7c824428215140db1bb859338764cb58458f081d92664f9053b50b3fbd2e4723121b68"
  "000000000000000000000000000000000f9e7ba9a86a8f7624aa2b42dcc8772e1af4ae115685e60abc2c9b90242167acef3d0be4050bf935eed7c3b6fc7ba77e"
  "000000000000000000000000000000000d22c3652d0dc6f0fc9316e14268477c2049ef772e852108d269d9c38dba1d4802e8dae479818184c08f9a569d878451";
const std::string kG2sum =
  "000000000000000000000000000000000b54a8a7b08bd6827ed9a797de216b8c9057b3a9ca93e2f88e7f04f19accc42da90d883632b9ca4dc38d013f71ede4db"
  "00000000000000000000000000000000077eba4eecf0bd764dce8ed5f45040dd8f3b3427cb35230509482c14651713282946306247866dfe39a8e33016fcbe52"
  "0000000000000000000000000000000014e60a76a29ef85cbd69f251b9f29147b67cfe3ed2823d3f9776b3a0efd2731941d47436dc6d2b58d9e65f8438bad073"
  "000000000000000000000000000000001586c3c910d95754fef7a732df78e279c3d37431c6a2b77e67a00c7c130a8fcd4d19f159cbeb997a178108fffffcbd20";
const std::string kG2two =
  "000000000000000000000000000000001638533957d540a9d2370f17cc7ed5863bc0b995b8825e0ee1ea1e1e4d00dbae81f14b0bf3611b78c952aacab827a053"
  "000000000000000000000000000000000a4edef9c1ed7f729f520e47730a124fd70662a904ba1074728114d1031e1572c6c886f6b57ec72a6178288c47c33577"
  "000000000000000000000000000000000468fb440d82b0630aeb8dca2b5256789a66da69bf91009cbfe6bd221e47aa8ae88dece9764bf3bd999d95d71e4c9899"
  "000000000000000000000000000000000f6d4552fa65dd2638b361543f887136a43253d9c66c411697003f7a13c308f5422e1aa0a59c8967acdefd8b6e36ccf3";
// Derived with separate affine arithmetic: 2*A + 3*B + 5*(A + B) = 7*A + 8*B.
const std::string kG1msm =
  "000000000000000000000000000000001506be68403b0111307518e01e99d48763dc6df55420d5584d49ec19d1f56357f0db3dc43202280d7c6e69f7a5e66ed3"
  "000000000000000000000000000000000632fad42a0b758213ae143c70e226f097798ee632048e6c11e23d4cf069ba3a70cd026e11924d2d88ad0ac902a7ff86";
const std::string kG2msm =
  "0000000000000000000000000000000002fbf03fc0178fe09a5469324e906efc527b92fb314a5de5e706e06f0884f9b64868572ad04453ba674fc6958843df94"
  "000000000000000000000000000000000b2d706faa4ca87df3d479e1f9676f29e12455209a2b257257e762ec6b834720e3acbacaa3f03058fc454d713e7bbee4"
  "000000000000000000000000000000000846678401066e85b4bffe842c293d0f82c4fc880a8f11ca33cecdf2831aa57564b3ed98726ec0b29df20c5659dce901"
  "000000000000000000000000000000000f0b5e5f1b589062e11f98edc39091e62d384f4dd6b3218f94782b478a9b97a9eb969c01a3c31cdbba76e5c08cd250c3";
// Derived: (0, 2) has order 3, since its tangent has slope 0 and its double is
// (0, -2). It is on the G1 curve and outside the subgroup.
const std::string kG1outside = std::string(255, '0') + "2";
const std::string kG1outsideTwo =
  "00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
  "000000000000000000000000000000001a0111ea397fe69a4b1ba7b6434bacd764774b84f38512bf6730d2a0f6b0f6241eabfffeb153ffffb9feffffffffaaa9";
// Derived: the G2 curve point with the smallest x = (n, 0); not of the group order.
const std::string kG2outside =
  "00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000002"
  "00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
  "0000000000000000000000000000000018c6b864ae17dc9da64203ffefb966306425a7bc6aeb7c75247438372716284a4173830420cd476ba1a365b95bfcec38"
  "00000000000000000000000000000000172e93db764a8400a7d5071b6b6f5de0da2f0f4a063119abca014006b7c40a2cfe291a1924e65db0d6d0fcfbf3bf3d5c";
// Off the curve: the last digit of x (evmone g1_add_not_on_curve) or of y changed.
const std::string kG1offCurve = kG1.substr(0, 127) + "a" + kG1.substr(128);
const std::string kG2offCurve = kG2.substr(0, 511) + "f";
// Derived: the first field value plus p, so the same point, not reduced.
const std::string kG1tooLarge =
  "0000000000000000000000000000000031f2e5916b17be2e71b10b4292f558e727dfd7d48af9cbc5087f0ce00dcca27c8b01e83eaace1aefb539f00adb227166" +
  kG1.substr(128);
const std::string kG2tooLarge =
  "000000000000000000000000000000001c4bb49d2a0ef12b7123acdd7110bd292b5bc659edc54dc21b81de057194c79b2a5803255959bbef8e7f56c8c1216863" +
  kG2.substr(128);

// --- Host ---------------------------------------------------------------------
Address at(uint16_t n) {
  Bytes raw(20, 0);
  raw[18] = static_cast<uint8_t>(n >> 8);
  raw[19] = static_cast<uint8_t>(n);
  return Address(raw);
}

const Address kSender = at(0xe601);
const Address kCaller = at(0xe602);

Storage& offlineStorage() {
  static const std::string path = Utils::getTestDumpPath() + "/precompileVectors";
  std::filesystem::create_directories(path);
  static Options options = SDKTestSuite::getOptionsForTest(
    path, false, "", 26656, 26657, 0, 1, {}, 0, 1000, "1s", "0s", 8545);
  static Blockchain chain(options, "precompile-vectors"); // Never started: no sockets.
  return chain.storage();
}

// Outputs are compared as hex text. Catch2 prints a byte vector as raw characters,
// and its line wrapping aborts on 0xff instead of reporting the failed row.
struct Outcome {
  bool ok;
  std::string output;
  uint64_t gasUsed;
  std::string error;
};

struct Fixture {
  std::unique_ptr<evmc_vm, decltype(&evmc_destroy)> vm{evmc_create_evmone(), evmc_destroy};
  ExecutionContext::Accounts accounts;
  ExecutionContext::Storage slots;
  ExecutionContext::Contracts contracts;
  ExecutionContext::EVMContracts evmContracts;
  ExecutionContext context = ExecutionContext::Builder()
    .accounts(accounts).storage(slots).contracts(contracts).evmContracts(evmContracts)
    .blockGasLimit(30'000'000).blockNumber(kActive).blockTimestamp(1).txIndex(0)
    .blockCoinbase(Address{}).txOrigin(kSender).blockHash(Hash{}).txHash(Hash{})
    .chainId(uint256_t(1)).txGasPrice(uint256_t(0)).build();

  // Calldata: target word, gas word, precompile input.  Returns the STATICCALL
  // status word followed by the precompile's returndata.
  Fixture() {
    REQUIRE(vm != nullptr);
    const Bytes code{
      0x60, 0x40, 0x36, 0x03, 0x60, 0x40, 0x5f, 0x37, // CALLDATACOPY(0, 64, size - 64)
      0x5f, 0x5f, 0x60, 0x40, 0x36, 0x03, 0x5f,       // out 0, 0; in 0, size - 64
      0x5f, 0x35, 0x60, 0x20, 0x35, 0xfa,             // target, gas, STATICCALL
      0x5f, 0x52, 0x3d, 0x5f, 0x60, 0x20, 0x3e,       // MSTORE(0, status); RETURNDATACOPY(32, 0, all)
      0x3d, 0x60, 0x20, 0x01, 0x5f, 0xf3};            // RETURN(0, 32 + all)
    const Hash hash = Utils::sha3(code);
    context.createAccount(kSender);
    auto account = context.createAccount(kCaller);
    account.setCode(context.checkEVMContract(hash, code), hash);
    account.setContractType(ContractType::EVM);
    context.commit();
  }

  Outcome call(const Address& target, const Bytes& input, uint64_t budget = kBudget) {
    Gas gas(budget);
    EncodedCallMessage message(kSender, target, gas, uint256_t(0), View<Bytes>(input));
    ContractHost host(vm.get(), offlineStorage(), Hash{}, context);
    try {
      const Bytes output = host.execute(message);
      return {true, Hex::fromBytes(output).get(), budget - uint64_t(gas), {}};
    } catch (const std::exception& error) {
      return {false, {}, budget - uint64_t(gas), error.what()};
    }
  }

  // The STATICCALL route of a contract, with an exact gas limit for the precompile.
  std::string nested(uint16_t target, uint64_t gasLimit, const std::string& input) {
    const Outcome result = call(kCaller, Hex::toBytes(word(target) + word(gasLimit) + input));
    REQUIRE(result.ok);
    return result.output;
  }
};

struct Accepted { std::string name; uint16_t address; std::string input; std::string output; uint64_t gas; };
struct Rejected { std::string name; uint16_t address; std::string input; };

const std::string kTrue = word(1);
const std::string kFalse = word(0);

const std::vector<Accepted> kAccepted{
  // EIP-196 and EIP-197, priced by EIP-1108.
  {"bn254 add", 0x06, kBnA + kBnB, kBnAplusB, 150},
  {"bn254 add doubles", 0x06, kBnG + kBnG, kBnTwoG, 150},
  {"bn254 add pads a short input with zeros", 0x06, kBnA, kBnA, 150},
  {"bn254 add ignores extra input", 0x06, kBnA + kBnB + "ff", kBnAplusB, 150},
  {"bn254 multiply", 0x07, kBnMulPoint + kBnMulScalar, kBnMulResult, 6'000},
  {"bn254 multiply above the order", 0x07, kBnMulPoint2 + kBnMulScalar2, kBnMulPoint, 6'000},
  {"bn254 pairing holds", 0x08, kBnP1 + kBnQ1 + kBnP2 + kBnQ2, kTrue, 45'000 + 2 * 34'000},
  {"bn254 pairing does not hold", 0x08, kBnP17 + kBnQ + kBnP + kBnQminus16, kFalse, 45'000 + 2 * 34'000},
  // EIP-4844.
  {"KZG point evaluation", 0x0a, kKzgHash + kKzgZ + kKzgY + kKzgCommitment + kKzgProof, kKzgResult, 50'000},
  // EIP-2537.  Multi-point prices are count * price * discount / 1000, with the
  // discounts 1000 and 848 (G1) or 1000 and 923 (G2) for one and three pairs.
  {"G1 add", 0x0b, kG1 + kG1b, kG1sum, 375},
  {"G1 add doubles", 0x0b, kG1 + kG1, kG1two, 375},
  {"G1 add accepts points outside the subgroup", 0x0b, kG1outside + kG1outside, kG1outsideTwo, 375},
  {"G1 multiply, one pair", 0x0c, kG1 + word(2), kG1two, 12'000},
  {"G1 multiply, three pairs", 0x0c,
    kG1 + word(2) + kG1b + word(3) + kG1sum + word(5), kG1msm, 30'528},
  {"G2 add", 0x0d, kG2 + kG2b, kG2sum, 600},
  {"G2 add doubles", 0x0d, kG2 + kG2, kG2two, 600},
  {"G2 add accepts points outside the subgroup", 0x0d, kG2outside + std::string(512, '0'), kG2outside, 600},
  {"G2 multiply, one pair", 0x0e, kG2 + word(2), kG2two, 22'500},
  {"G2 multiply, three pairs", 0x0e,
    kG2 + word(2) + kG2b + word(3) + kG2sum + word(5), kG2msm, 62'302},
  // evmone paring_check_three_pairs_correct and paring_check_two_pairs_incorrect.
  {"BLS pairing holds", 0x0f, kG1 + kG2 + kG1b + kG2 + kG1sum + kG2neg, kTrue, 37'700 + 3 * 32'600},
  {"BLS pairing does not hold", 0x0f, kG1 + kG2 + kG1b + kG2neg, kFalse, 37'700 + 2 * 32'600},
};

// A valid input with its last byte removed, or with one byte added.
std::string cut(const std::string& input) { return input.substr(0, input.size() - 2); }

const std::string kKzgClaim = kKzgHash + kKzgZ + kKzgY + kKzgCommitment;

const std::vector<Rejected> kRejected{
  {"bn254 add, first point off the curve", 0x06, kBnOffCurve + kBnG},
  {"bn254 add, second point off the curve", 0x06, kBnG + kBnOffCurve},
  {"bn254 add, field value too large", 0x06, kBnTooLarge + kBnG},
  {"bn254 multiply, point off the curve", 0x07, kBnOffCurve + word(2)},
  {"bn254 multiply, field value too large", 0x07, kBnTooLarge + word(2)},
  {"bn254 pairing, G1 point off the curve", 0x08, kBnOffCurve + kBnQ1},
  {"bn254 pairing, G2 point off the curve", 0x08, kBnP1 + kBnQswapped},
  {"bn254 pairing, G1 field value too large", 0x08, kBnTooLarge + kBnQ1},
  {"bn254 pairing, G2 field value too large", 0x08, kBnP1 + kBnQtooLarge},
  {"bn254 pairing, G2 point outside the subgroup", 0x08, kBnP1 + kBnQoutside},
  {"bn254 pairing, one byte short", 0x08, cut(kBnP1 + kBnQ1)},
  {"bn254 pairing, one byte long", 0x08, kBnP1 + kBnQ1 + "00"},

  {"KZG, another claimed value", 0x0a, kKzgHash + kKzgZ + word(1) + kKzgCommitment + kKzgProof},
  {"KZG, another versioned hash", 0x0a, "02" + kKzgClaim.substr(2) + kKzgProof},
  {"KZG, z too large", 0x0a, kKzgHash + kKzgZtooLarge + kKzgY + kKzgCommitment + kKzgProof},
  {"KZG, y too large", 0x0a, kKzgHash + kKzgZ + kKzgYtooLarge + kKzgCommitment + kKzgProof},
  {"KZG, proof off the curve", 0x0a, kKzgClaim + kKzgProofOffCurve},
  {"KZG, proof outside the subgroup", 0x0a, kKzgClaim + kKzgProofOutside},
  {"KZG, one byte short", 0x0a, cut(kKzgClaim + kKzgProof)},
  {"KZG, one byte long", 0x0a, kKzgClaim + kKzgProof + "00"},

  {"G1 add, first point off the curve", 0x0b, kG1offCurve + kG1b},
  {"G1 add, second point off the curve", 0x0b, kG1b + kG1offCurve},
  {"G1 add, field value too large", 0x0b, kG1tooLarge + kG1b},
  {"G1 add, one byte short", 0x0b, cut(kG1 + kG1b)},
  {"G1 add, one byte long", 0x0b, kG1 + kG1b + "00"},
  // One pair and several pairs use different library calls.
  {"G1 multiply, point off the curve", 0x0c, kG1offCurve + word(2)},
  {"G1 multiply, field value too large", 0x0c, kG1tooLarge + word(2)},
  {"G1 multiply, point outside the subgroup", 0x0c, kG1outside + word(2)},
  {"G1 multiply, second point off the curve", 0x0c, kG1 + word(2) + kG1offCurve + word(3)},
  {"G1 multiply, second field value too large", 0x0c, kG1 + word(2) + kG1tooLarge + word(3)},
  {"G1 multiply, second point outside the subgroup", 0x0c, kG1 + word(2) + kG1outside + word(3)},
  {"G1 multiply, empty input", 0x0c, ""},
  {"G1 multiply, one byte short", 0x0c, cut(kG1 + word(2))},
  {"G1 multiply, one byte long", 0x0c, kG1 + word(2) + "00"},

  {"G2 add, first point off the curve", 0x0d, kG2offCurve + kG2b},
  {"G2 add, second point off the curve", 0x0d, kG2b + kG2offCurve},
  {"G2 add, field value too large", 0x0d, kG2tooLarge + kG2b},
  {"G2 add, one byte short", 0x0d, cut(kG2 + kG2b)},
  {"G2 add, one byte long", 0x0d, kG2 + kG2b + "00"},
  {"G2 multiply, point off the curve", 0x0e, kG2offCurve + word(2)},
  {"G2 multiply, field value too large", 0x0e, kG2tooLarge + word(2)},
  {"G2 multiply, point outside the subgroup", 0x0e, kG2outside + word(2)},
  {"G2 multiply, second point off the curve", 0x0e, kG2 + word(2) + kG2offCurve + word(3)},
  {"G2 multiply, second field value too large", 0x0e, kG2 + word(2) + kG2tooLarge + word(3)},
  {"G2 multiply, second point outside the subgroup", 0x0e, kG2 + word(2) + kG2outside + word(3)},
  {"G2 multiply, empty input", 0x0e, ""},
  {"G2 multiply, one byte short", 0x0e, cut(kG2 + word(2))},
  {"G2 multiply, one byte long", 0x0e, kG2 + word(2) + "00"},

  {"BLS pairing, G1 point off the curve", 0x0f, kG1offCurve + kG2},
  {"BLS pairing, G2 point off the curve", 0x0f, kG1 + kG2offCurve},
  {"BLS pairing, G1 field value too large", 0x0f, kG1tooLarge + kG2},
  {"BLS pairing, G2 field value too large", 0x0f, kG1 + kG2tooLarge},
  // A point of order 3 pairs to one, so only the subgroup check can reject it.
  {"BLS pairing, G1 point outside the subgroup", 0x0f, kG1outside + kG2},
  {"BLS pairing, G2 point outside the subgroup", 0x0f, kG1 + kG2outside},
  {"BLS pairing, empty input", 0x0f, ""},
  {"BLS pairing, one byte short", 0x0f, cut(kG1 + kG2)},
  {"BLS pairing, one byte long", 0x0f, kG1 + kG2 + "00"},
};

} // namespace precompile_vectors

TEST_CASE("bn254, KZG and BLS precompiles return published results at exact gas through the host",
          "[regression][precompile-vectors]") {
  using namespace precompile_vectors;
  for (const auto& row : kAccepted) {
    CAPTURE(row.name);
    Fixture fixture;
    const Outcome direct = fixture.call(at(row.address), Hex::toBytes(row.input));
    CHECK(direct.ok);
    CHECK(direct.output == row.output);
    CHECK(direct.gasUsed == CONTRACT_EXECUTION_COST + row.gas);

    CHECK(fixture.nested(row.address, row.gas, row.input) == word(1) + row.output);
    CHECK(fixture.nested(row.address, row.gas - 1, row.input) == word(0));
  }
}

TEST_CASE("bn254, KZG and BLS precompiles reject invalid points, field values and lengths",
          "[regression][precompile-vectors]") {
  using namespace precompile_vectors;
  for (const auto& row : kRejected) {
    CAPTURE(row.name);
    Fixture fixture;
    const Outcome direct = fixture.call(at(row.address), Hex::toBytes(row.input));
    CHECK_FALSE(direct.ok);
    CHECK(direct.error == PrecompileFailure{}.what());
    CHECK(direct.gasUsed == kBudget);

    CHECK(fixture.nested(row.address, 1'000'000, row.input) == word(0));
  }
}
