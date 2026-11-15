/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#include "libs/catch2/catch_amalgamated.hpp"

#include "contract/contractmanager.h"
#include "contract/templates/dexv2/dexv2pair.h"
#include "contract/templates/dexv2/dexv2factory.h"
#include "contract/templates/dexv2/dexv2router02.h"
#include "contract/templates/nativewrapper.h"
#include "contract/abi.h"
#include "contract/common.h"
#include "contract/gas.h"
#include "contract/packedmessages.h"

#include "utils/db.h"
#include "utils/options.h"

#include "core/state.h"

#include "../../sdktestsuite.hpp"

#include <utility>

  /*
   * // SPDX-License-Identifier: MIT
   * pragma solidity 0.8.30;
   * import "@openzeppelin/contracts/token/ERC20/ERC20.sol";
   * contract NativeWrapper is ERC20 {
   *   constructor() ERC20("NativeWrapper", "NWP") {
   *   }
   *   function deposit() payable external {
   *     _mint(msg.sender, msg.value);
   *   }
   *   function withdraw(uint256 value) external {
   *     require(balanceOf(msg.sender) >= value);
   *     _burn(msg.sender, value);
   *     payable(msg.sender).transfer(value);
   *   }
   * }
   */

  Bytes nativeWrapperBytecode = Hex::toBytes("0x608060405234801561000f575f5ffd5b506040518060400160405280600d81526020017f4e617469766557726170706572000000000000000000000000000000000000008152506040518060400160405280600381526020017f4e57500000000000000000000000000000000000000000000000000000000000815250816003908161008b91906102e0565b50806004908161009b91906102e0565b5050506103af565b5f81519050919050565b7f4e487b71000000000000000000000000000000000000000000000000000000005f52604160045260245ffd5b7f4e487b71000000000000000000000000000000000000000000000000000000005f52602260045260245ffd5b5f600282049050600182168061011e57607f821691505b602082108103610131576101306100da565b5b50919050565b5f819050815f5260205f209050919050565b5f6020601f8301049050919050565b5f82821b905092915050565b5f600883026101937fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff82610158565b61019d8683610158565b95508019841693508086168417925050509392505050565b5f819050919050565b5f819050919050565b5f6101e16101dc6101d7846101b5565b6101be565b6101b5565b9050919050565b5f819050919050565b6101fa836101c7565b61020e610206826101e8565b848454610164565b825550505050565b5f5f905090565b610225610216565b6102308184846101f1565b505050565b5b81811015610253576102485f8261021d565b600181019050610236565b5050565b601f8211156102985761026981610137565b61027284610149565b81016020851015610281578190505b61029561028d85610149565b830182610235565b50505b505050565b5f82821c905092915050565b5f6102b85f198460080261029d565b1980831691505092915050565b5f6102d083836102a9565b9150826002028217905092915050565b6102e9826100a3565b67ffffffffffffffff811115610302576103016100ad565b5b61030c8254610107565b610317828285610257565b5f60209050601f831160018114610348575f8415610336578287015190505b61034085826102c5565b8655506103a7565b601f19841661035686610137565b5f5b8281101561037d57848901518255600182019150602085019450602081019050610358565b8683101561039a5784890151610396601f8916826102a9565b8355505b6001600288020188555050505b505050505050565b611023806103bc5f395ff3fe60806040526004361061009b575f3560e01c8063313ce56711610063578063313ce5671461019357806370a08231146101bd57806395d89b41146101f9578063a9059cbb14610223578063d0e30db01461025f578063dd62ed3e146102695761009b565b806306fdde031461009f578063095ea7b3146100c957806318160ddd1461010557806323b872dd1461012f5780632e1a7d4d1461016b575b5f5ffd5b3480156100aa575f5ffd5b506100b36102a5565b6040516100c09190610c71565b60405180910390f35b3480156100d4575f5ffd5b506100ef60048036038101906100ea9190610d22565b610335565b6040516100fc9190610d7a565b60405180910390f35b348015610110575f5ffd5b50610119610357565b6040516101269190610da2565b60405180910390f35b34801561013a575f5ffd5b5061015560048036038101906101509190610dbb565b610360565b6040516101629190610d7a565b60405180910390f35b348015610176575f5ffd5b50610191600480360381019061018c9190610e0b565b61038e565b005b34801561019e575f5ffd5b506101a76103f3565b6040516101b49190610e51565b60405180910390f35b3480156101c8575f5ffd5b506101e360048036038101906101de9190610e6a565b6103fb565b6040516101f09190610da2565b60405180910390f35b348015610204575f5ffd5b5061020d610440565b60405161021a9190610c71565b60405180910390f35b34801561022e575f5ffd5b5061024960048036038101906102449190610d22565b6104d0565b6040516102569190610d7a565b60405180910390f35b6102676104f2565b005b348015610274575f5ffd5b5061028f600480360381019061028a9190610e95565b6104fe565b60405161029c9190610da2565b60405180910390f35b6060600380546102b490610f00565b80601f01602080910402602001604051908101604052809291908181526020018280546102e090610f00565b801561032b5780601f106103025761010080835404028352916020019161032b565b820191905f5260205f20905b81548152906001019060200180831161030e57829003601f168201915b5050505050905090565b5f5f61033f610580565b905061034c818585610587565b600191505092915050565b5f600254905090565b5f5f61036a610580565b9050610377858285610599565b61038285858561062b565b60019150509392505050565b80610398336103fb565b10156103a2575f5ffd5b6103ac338261071b565b3373ffffffffffffffffffffffffffffffffffffffff166108fc8290811502906040515f60405180830381858888f193505050501580156103ef573d5f5f3e3d5ffd5b5050565b5f6012905090565b5f5f5f8373ffffffffffffffffffffffffffffffffffffffff1673ffffffffffffffffffffffffffffffffffffffff1681526020019081526020015f20549050919050565b60606004805461044f90610f00565b80601f016020809104026020016040519081016040528092919081815260200182805461047b90610f00565b80156104c65780601f1061049d576101008083540402835291602001916104c6565b820191905f5260205f20905b8154815290600101906020018083116104a957829003601f168201915b5050505050905090565b5f5f6104da610580565b90506104e781858561062b565b600191505092915050565b6104fc333461079a565b565b5f60015f8473ffffffffffffffffffffffffffffffffffffffff1673ffffffffffffffffffffffffffffffffffffffff1681526020019081526020015f205f8373ffffffffffffffffffffffffffffffffffffffff1673ffffffffffffffffffffffffffffffffffffffff1681526020019081526020015f2054905092915050565b5f33905090565b6105948383836001610819565b505050565b5f6105a484846104fe565b90507fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff81146106255781811015610616578281836040517ffb8f41b200000000000000000000000000000000000000000000000000000000815260040161060d93929190610f3f565b60405180910390fd5b61062484848484035f610819565b5b50505050565b5f73ffffffffffffffffffffffffffffffffffffffff168373ffffffffffffffffffffffffffffffffffffffff160361069b575f6040517f96c6fd1e0000000000000000000000000000000000000000000000000000000081526004016106929190610f74565b60405180910390fd5b5f73ffffffffffffffffffffffffffffffffffffffff168273ffffffffffffffffffffffffffffffffffffffff160361070b575f6040517fec442f050000000000000000000000000000000000000000000000000000000081526004016107029190610f74565b60405180910390fd5b6107168383836109e8565b505050565b5f73ffffffffffffffffffffffffffffffffffffffff168273ffffffffffffffffffffffffffffffffffffffff160361078b575f6040517f96c6fd1e0000000000000000000000000000000000000000000000000000000081526004016107829190610f74565b60405180910390fd5b610796825f836109e8565b5050565b5f73ffffffffffffffffffffffffffffffffffffffff168273ffffffffffffffffffffffffffffffffffffffff160361080a575f6040517fec442f050000000000000000000000000000000000000000000000000000000081526004016108019190610f74565b60405180910390fd5b6108155f83836109e8565b5050565b5f73ffffffffffffffffffffffffffffffffffffffff168473ffffffffffffffffffffffffffffffffffffffff1603610889575f6040517fe602df050000000000000000000000000000000000000000000000000000000081526004016108809190610f74565b60405180910390fd5b5f73ffffffffffffffffffffffffffffffffffffffff168373ffffffffffffffffffffffffffffffffffffffff16036108f9575f6040517f94280d620000000000000000000000000000000000000000000000000000000081526004016108f09190610f74565b60405180910390fd5b8160015f8673ffffffffffffffffffffffffffffffffffffffff1673ffffffffffffffffffffffffffffffffffffffff1681526020019081526020015f205f8573ffffffffffffffffffffffffffffffffffffffff1673ffffffffffffffffffffffffffffffffffffffff1681526020019081526020015f208190555080156109e2578273ffffffffffffffffffffffffffffffffffffffff168473ffffffffffffffffffffffffffffffffffffffff167f8c5be1e5ebec7d5bd14f71427d1e84f3dd0314c0f7b2291e5b200ac8c7c3b925846040516109d99190610da2565b60405180910390a35b50505050565b5f73ffffffffffffffffffffffffffffffffffffffff168373ffffffffffffffffffffffffffffffffffffffff1603610a38578060025f828254610a2c9190610fba565b92505081905550610b06565b5f5f5f8573ffffffffffffffffffffffffffffffffffffffff1673ffffffffffffffffffffffffffffffffffffffff1681526020019081526020015f2054905081811015610ac1578381836040517fe450d38c000000000000000000000000000000000000000000000000000000008152600401610ab893929190610f3f565b60405180910390fd5b8181035f5f8673ffffffffffffffffffffffffffffffffffffffff1673ffffffffffffffffffffffffffffffffffffffff1681526020019081526020015f2081905550505b5f73ffffffffffffffffffffffffffffffffffffffff168273ffffffffffffffffffffffffffffffffffffffff1603610b4d578060025f8282540392505081905550610b97565b805f5f8473ffffffffffffffffffffffffffffffffffffffff1673ffffffffffffffffffffffffffffffffffffffff1681526020019081526020015f205f82825401925050819055505b8173ffffffffffffffffffffffffffffffffffffffff168373ffffffffffffffffffffffffffffffffffffffff167fddf252ad1be2c89b69c2b068fc378daa952ba7f163c4a11628f55a4df523b3ef83604051610bf49190610da2565b60405180910390a3505050565b5f81519050919050565b5f82825260208201905092915050565b8281835e5f83830152505050565b5f601f19601f8301169050919050565b5f610c4382610c01565b610c4d8185610c0b565b9350610c5d818560208601610c1b565b610c6681610c29565b840191505092915050565b5f6020820190508181035f830152610c898184610c39565b905092915050565b5f5ffd5b5f73ffffffffffffffffffffffffffffffffffffffff82169050919050565b5f610cbe82610c95565b9050919050565b610cce81610cb4565b8114610cd8575f5ffd5b50565b5f81359050610ce981610cc5565b92915050565b5f819050919050565b610d0181610cef565b8114610d0b575f5ffd5b50565b5f81359050610d1c81610cf8565b92915050565b5f5f60408385031215610d3857610d37610c91565b5b5f610d4585828601610cdb565b9250506020610d5685828601610d0e565b9150509250929050565b5f8115159050919050565b610d7481610d60565b82525050565b5f602082019050610d8d5f830184610d6b565b92915050565b610d9c81610cef565b82525050565b5f602082019050610db55f830184610d93565b92915050565b5f5f5f60608486031215610dd257610dd1610c91565b5b5f610ddf86828701610cdb565b9350506020610df086828701610cdb565b9250506040610e0186828701610d0e565b9150509250925092565b5f60208284031215610e2057610e1f610c91565b5b5f610e2d84828501610d0e565b91505092915050565b5f60ff82169050919050565b610e4b81610e36565b82525050565b5f602082019050610e645f830184610e42565b92915050565b5f60208284031215610e7f57610e7e610c91565b5b5f610e8c84828501610cdb565b91505092915050565b5f5f60408385031215610eab57610eaa610c91565b5b5f610eb885828601610cdb565b9250506020610ec985828601610cdb565b9150509250929050565b7f4e487b71000000000000000000000000000000000000000000000000000000005f52602260045260245ffd5b5f6002820490506001821680610f1757607f821691505b602082108103610f2a57610f29610ed3565b5b50919050565b610f3981610cb4565b82525050565b5f606082019050610f525f830186610f30565b610f5f6020830185610d93565b610f6c6040830184610d93565b949350505050565b5f602082019050610f875f830184610f30565b92915050565b7f4e487b71000000000000000000000000000000000000000000000000000000005f52601160045260245ffd5b5f610fc482610cef565b9150610fcf83610cef565b9250828201905080821115610fe757610fe6610f8d565b5b9291505056fea2646970667358221220ae5050575971f414bc57fc944c5da15054eb9d90ba3bf56831fb500bc81acee464736f6c634300081e0033");

namespace TUQ112x112 {
  TEST_CASE("UQ112x112 Namespace Test", "[integration][contract][dexv2][uq112x112]") {
    SECTION("UQ112x112 Coverage") {
      // Q112 = 5192296858534827628530496329220096
      uint224_t enc = UQ112x112::encode(1024);
      REQUIRE(enc == uint224_t("5316911983139663491615228241121378304"));
      uint224_t div = UQ112x112::uqdiv(uint224_t("123456789000"), uint112_t("1234567890"));
      REQUIRE(div == uint224_t(100));
    }
  }
}

namespace TDEXV2 {
  TEST_CASE("DEXV2 Pair Test", "[integration][contract][dexv2][dexv2pair]") {
    SECTION("Deploy + Dump DEXV2Pair") {
      Address pair;
      Address tokenA;
      Address tokenB;
      Address chainOwner(bytes::hex("0x00dead00665771855a34155f5e7405489df2c3c6"));
      std::unique_ptr<Options> options;
      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2Pair");
        pair = sdk.deployContract<DEXV2Pair>();
        tokenA = sdk.deployContract<ERC20>(
          std::string("TestTokenA"), std::string("TSTA"), uint8_t(18), uint256_t("1000000000000000000")
        );
        tokenB = sdk.deployContract<ERC20>(
          std::string("TestTokenB"), std::string("TSTB"), uint8_t(18), uint256_t("1000000000000000000")
        );
        sdk.callFunction(pair, &DEXV2Pair::initialize, tokenA, tokenB);
        REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::factory) == chainOwner);
        REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::token0) == tokenA);
        REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::token1) == tokenB);
        REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::price0CumulativeLast) == 0);
        REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::price1CumulativeLast) == 0);
        REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::kLast) == 0);
        std::tuple<uint256_t, uint256_t, uint256_t> reservesOutput = sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
        REQUIRE(std::get<0>(reservesOutput) == 0);
        REQUIRE(std::get<1>(reservesOutput) == 0);
        REQUIRE(std::get<2>(reservesOutput) == 0);

        // Dump to database
        options = std::make_unique<Options>(sdk.getOptions());
        sdk.saveSnapshot();
      }

      // SDKTestSuite should automatically load the state from the DB if we construct it with an Options object
      // (The createNewEnvironment DELETES the DB if any is found)
      SDKTestSuite sdk(*options);
      REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::factory) == chainOwner);
      REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::token0) == tokenA);
      REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::token1) == tokenB);
      REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::price0CumulativeLast) == 0);
      REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::price1CumulativeLast) == 0);
      REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::kLast) == 0);
      std::tuple<uint256_t, uint256_t, uint256_t> reservesOutput = sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
      REQUIRE(std::get<0>(reservesOutput) == 0);
      REQUIRE(std::get<1>(reservesOutput) == 0);
      REQUIRE(std::get<2>(reservesOutput) == 0);
    }
  }

  TEST_CASE("DEXV2 Router Test", "[integration][contract][dexv2][dexv2router]") {
    SECTION("Deploy + Dump DEXV2Router/Factory with a single pair") {
      Address tokenA;
      Address tokenB;
      Address wrapped;
      Address factory;
      Address router;
      Address pair;
      std::unique_ptr<Options> options;
      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2RouterSinglePair");
        tokenA = sdk.deployContract<ERC20>(std::string("TokenA"), std::string("TKNA"), uint8_t(18), uint256_t("10000000000000000000000"));
        tokenB = sdk.deployContract<ERC20>(std::string("TokenB"), std::string("TKNB"), uint8_t(18), uint256_t("10000000000000000000000"));
        wrapped = sdk.deployContract<NativeWrapper>(std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
        // Fee-setter authority is enforced against the stored role, so the
        // factory is deployed with an explicit feeToSetter (the chain owner)
        // before the authorized setter calls below.
        factory = sdk.deployContract<DEXV2Factory>(sdk.getChainOwnerAccount().address);
        router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
        sdk.callFunction(factory, &DEXV2Factory::createPair, tokenA, tokenB);
        pair = sdk.callViewFunction(factory, &DEXV2Factory::getPairByIndex, uint64_t(0));
        for (const auto& contract : sdk.getState().getCppContracts()) {
          if (contract.first == "TokenA") REQUIRE(contract.second == tokenA);
          if (contract.first == "TokenB") REQUIRE(contract.second == tokenB);
          if (contract.first == "NativeWrapper") REQUIRE(contract.second == wrapped);
          if (contract.first == "DEXV2Factory")  REQUIRE(contract.second == factory);
          if (contract.first == "DEXV2Router02") REQUIRE(contract.second == router);
        }
        // Dump to database
        options = std::make_unique<Options>(sdk.getOptions());
        sdk.saveSnapshot();
      }

      // SDKTestSuite should automatically load the state from the DB if we construct it with an Options object
      // (The createNewEnvironment DELETES the DB if any is found)
      SDKTestSuite sdk(*options);
      for (const auto& contract : sdk.getState().getCppContracts()) {
        if (contract.first == "TokenA") REQUIRE(contract.second == tokenA);
        if (contract.first == "TokenB") REQUIRE(contract.second == tokenB);
        if (contract.first == "NativeWrapper") REQUIRE(contract.second == wrapped);
        if (contract.first == "DEXV2Factory")  REQUIRE(contract.second == factory);
        if (contract.first == "DEXV2Router02") REQUIRE(contract.second == router);
      }

      // For coverage
      REQUIRE(sdk.callViewFunction(router, &DEXV2Router02::factory) == factory);
      REQUIRE(sdk.callViewFunction(router, &DEXV2Router02::wrappedNative) == wrapped);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeTo) == Address());
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeToSetter) == sdk.getChainOwnerAccount().address);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::allPairsLength) == 1);
      std::vector<Address> allPairs = sdk.callViewFunction(factory, &DEXV2Factory::allPairs);
      REQUIRE(allPairs.size() == 1);
      REQUIRE(allPairs[0] == pair);
      Address add(bytes::hex("0x1234567890123456789012345678901234567890"));
      sdk.callFunction(factory, &DEXV2Factory::setFeeTo, add);
      sdk.callFunction(factory, &DEXV2Factory::setFeeToSetter, add);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeTo) == add);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeToSetter) == add);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, factory) == Address());

      // For coverage (createPair)
      //REQUIRE_THROWS(sdk.callFunction(factory, &DEXV2Factory::createPair, pair, pair)); // Identical addresses
      //REQUIRE_THROWS(sdk.callFunction(factory, &DEXV2Factory::createPair, Address(), pair)); // Zero address
      //REQUIRE_THROWS(sdk.callFunction(factory, &DEXV2Factory::createPair, tokenA, tokenB)); // Pair exists
    }

    SECTION("Deploy DEXV2 and add/remove liquidity to token/token pair") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2RouterLiqTokenTokenPair");
      Address tokenA = sdk.deployContract<ERC20>(std::string("TokenA"), std::string("TKNA"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address tokenB = sdk.deployContract<ERC20>(std::string("TokenB"), std::string("TKNB"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address wrapped = sdk.deployContract<NativeWrapper>(std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;
      for (const auto& contract : sdk.getState().getCppContracts()) {
        if (contract.first == "NativeWrapper") REQUIRE(contract.second == wrapped);
        if (contract.first == "DEXV2Factory")  REQUIRE(contract.second == factory);
        if (contract.first == "DEXV2Router02") REQUIRE(contract.second == router);
      }

      // Approve "router" so it can spend up to 10000 tokens from both sides
      // on behalf of "owner" (which already has the tokens).
      Hash approveATx = sdk.callFunction(tokenA, &ERC20::approve, router, uint256_t("10000000000000000000000"));
      Hash approveBTx = sdk.callFunction(tokenB, &ERC20::approve, router, uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::allowance, owner, router) == uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::allowance, owner, router) == uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner) == uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner) == uint256_t("10000000000000000000000"));

      // Add liquidity of 100 from A and 250 from B
      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;  // 60 seconds
      // tokenA, tokenB, amountADesired, amountBDesired, amountAMin, amountBMin, to, deadline
      Hash addLiquidityTx = sdk.callFunction(router, &DEXV2Router02::addLiquidity,
        tokenA, tokenB, uint256_t("100000000000000000000"), uint256_t("250000000000000000000"),
        uint256_t(0), uint256_t(0), owner, deadline
      );

      auto additionalTxData = sdk.getStorage().getTxAdditionalData(addLiquidityTx);

      // Check if operation worked sucessfully
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);
      uint256_t ownerTknA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      uint256_t ownerTknB = sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner);
      uint256_t pairTknA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, pair);
      uint256_t pairTknB = sdk.callViewFunction(tokenB, &ERC20::balanceOf, pair);
      REQUIRE(ownerTknA == uint256_t("9900000000000000000000"));
      REQUIRE(ownerTknB == uint256_t("9750000000000000000000"));
      REQUIRE(pairTknA == uint256_t("100000000000000000000"));
      REQUIRE(pairTknB == uint256_t("250000000000000000000"));

      // Approve "pair" so it can allow up to 10000 liquidity tokens to be
      // withdrawn by the "owner" (which has much less than that)
      Hash approvePairTx = sdk.callFunction(pair, &ERC20::approve, router, uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(pair, &ERC20::allowance, owner, router) == uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == uint256_t("158113883008418965599"));

      // Remove 50 liquidity tokens from the pair
      deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;  // 60 seconds
      // tokenA, tokenB, liquidity, amountAMin, amountBMin, to, deadline
      Hash removeLiquidityTx = sdk.callFunction(router, &DEXV2Router02::removeLiquidity,
        tokenA, tokenB, uint256_t("50000000000000000000"), uint256_t(0), uint256_t(0), owner, deadline
      );

      // Check if operation worked successfully
      pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);
      ownerTknA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      ownerTknB = sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner);
      pairTknA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, pair);
      pairTknB = sdk.callViewFunction(tokenB, &ERC20::balanceOf, pair);
      REQUIRE(ownerTknA == uint256_t("9931622776601683793320"));
      REQUIRE(ownerTknB == uint256_t("9829056941504209483300"));
      REQUIRE(pairTknA == uint256_t("68377223398316206680"));
      REQUIRE(pairTknB == uint256_t("170943058495790516700"));

      // For coverage (ensure() and throws on removeLiquidity())
      /*REQUIRE_THROWS(sdk.callFunction(router, &DEXV2Router02::removeLiquidity,
        tokenA, tokenB, uint256_t("5000000000000000000"),
        uint256_t(0), uint256_t(0), owner, uint256_t(0) // deadline always expired
      ));
      REQUIRE_THROWS(sdk.callFunction(router, &DEXV2Router02::removeLiquidity,
        tokenA, tokenB, uint256_t("5000000000000000000"),
        uint256_t("500000000000000000000"), uint256_t(0), owner, deadline // insufficient amountA (500)
      ));
      REQUIRE_THROWS(sdk.callFunction(router, &DEXV2Router02::removeLiquidity,
        tokenA, tokenB, uint256_t("5000000000000000000"),
        uint256_t(0), uint256_t("500000000000000000000"), owner, deadline // insufficient amountB (500)
      ));*/
      // For coverage (sync and skim)
      sdk.callFunction(pair, &DEXV2Pair::sync);
      sdk.callFunction(pair, &DEXV2Pair::skim, owner);
    }

    SECTION("Deploy DEXV2 and add/remove liquidity to token/native pair") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2RouterLiqTokenNativePair");
      Address tokenA = sdk.deployContract<ERC20>(std::string("TokenA"), std::string("TKNA"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address wrapped = sdk.deployContract<NativeWrapper>(std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;
      for (const auto& contract : sdk.getState().getCppContracts()) {
        if (contract.first == "NativeWrapper") REQUIRE(contract.second == wrapped);
        if (contract.first == "DEXV2Factory")  REQUIRE(contract.second == factory);
        if (contract.first == "DEXV2Router02") REQUIRE(contract.second == router);
      }

      // Approve "router" so it can spend up to 10000 TKNA on behalf of "owner"
      Hash approveATx = sdk.callFunction(tokenA, &ERC20::approve, router, uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::allowance, owner, router) == uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner) == uint256_t("10000000000000000000000"));

      uint256_t ownerNativeBeforeAddLiq = sdk.getNativeBalance(owner);
      // Add liquidity of 100 WSPARQ and 100 TKNA
      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;  // 60 seconds
      // token, amountTokenDesired, amountTokenMin, amountNativeMin, to, deadline
      Hash addLiquidityTx = sdk.callFunction(
        router, uint256_t("100000000000000000000"), &DEXV2Router02::addLiquidityNative,
        tokenA, uint256_t("100000000000000000000"), uint256_t("100000000000000000000"),
        uint256_t("100000000000000000000"), owner, deadline
      );

      // Check if operation worked successfully
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, wrapped);
      uint256_t ownerTknA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      uint256_t ownerNative = sdk.getNativeBalance(owner);
      uint256_t pairTknA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, pair);
      uint256_t wrappedNative = sdk.getNativeBalance(wrapped);
      uint256_t pairNativeWrapped = sdk.callViewFunction(wrapped, &ERC20::balanceOf, pair);
      REQUIRE(ownerTknA == uint256_t("9900000000000000000000"));
      REQUIRE(ownerNative <= ownerNativeBeforeAddLiq - uint256_t("100000000000000000000") - (uint256_t(1000000000) * 21000));
      REQUIRE(pairTknA == uint256_t("100000000000000000000"));
      REQUIRE(wrappedNative == uint256_t("100000000000000000000"));
      REQUIRE(pairNativeWrapped == uint256_t("100000000000000000000"));

      // Approve "pair" so it can allow up to 10000 liquidity tokens to be
      // withdrawn by the "owner" (which has much less than that)
      Hash approvePairTx = sdk.callFunction(pair, &ERC20::approve, router, uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(pair, &ERC20::allowance, owner, router) == uint256_t("10000000000000000000000"));
      REQUIRE(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == uint256_t("99999999999999999000"));

      uint256_t ownerNativeBeforeSubLiq = sdk.getNativeBalance(owner);
      // Remove 50 liquidity tokens
      deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;  // 60 seconds
      // token, liquidity, amountTokenMin, amountNativeMin, to, deadline
      // removeLiquidityNative only returns the withdrawn native leg; it consumes
      // no native input. Attaching value here would become unexplained router
      // balance (and the fixed router safely rejects it), so this legacy case
      // calls the route with zero value and verifies the withdrawal itself.
      Hash removeLiquidityTx = sdk.callFunction(
        router, uint256_t(0), &DEXV2Router02::removeLiquidityNative,
        tokenA, uint256_t("50000000000000000000"), uint256_t("10000000000000000000"),
        uint256_t("10000000000000000000"), owner, deadline
      );

      // Check if operation worked successfully
      pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, wrapped);
      ownerTknA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      ownerNative = sdk.getNativeBalance(owner);
      pairTknA = sdk.callViewFunction(tokenA, &ERC20::balanceOf, pair);
      wrappedNative = sdk.getNativeBalance(wrapped);
      pairNativeWrapped = sdk.callViewFunction(wrapped, &ERC20::balanceOf, pair);
      REQUIRE(ownerTknA == uint256_t("9950000000000000000000"));
      REQUIRE(ownerNative >= ownerNativeBeforeSubLiq - uint256_t("100000000000000000000") - (uint256_t(1000000000) * 21000));
      REQUIRE(pairTknA == uint256_t("50000000000000000000"));
      REQUIRE(wrappedNative == uint256_t("50000000000000000000"));
      REQUIRE(pairNativeWrapped == uint256_t("50000000000000000000"));
    }
    SECTION("swapExactTokensForTokens") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(std::string("testSwapExactTokensForTokens"));

      Address tokenA = sdk.deployContract<ERC20>(std::string("TokenA"), std::string("TKNA"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address tokenB = sdk.deployContract<ERC20>(std::string("TokenB"), std::string("TKNB"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address wrapped = sdk.deployContract<NativeWrapper>(std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;

      sdk.callFunction(factory, &DEXV2Factory::createPair, tokenA, tokenB);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);

      sdk.callFunction(tokenA, &ERC20::approve, router, uint256_t("10000000000000000000000"));
      sdk.callFunction(tokenB, &ERC20::approve, router, uint256_t("10000000000000000000000"));

      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;

      sdk.callFunction(router, &DEXV2Router02::addLiquidity,
        tokenA, tokenB, uint256_t("500000000000000000000"), uint256_t("500000000000000000000"), uint256_t(0), uint256_t(0), owner, deadline);

      std::vector<Address> path = {tokenA, tokenB};
      sdk.callFunction(router, &DEXV2Router02::swapExactTokensForTokens,
        uint256_t("1000000000000000000"), uint256_t("0"), path, owner, deadline);
      uint256_t tokenABalance = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      uint256_t tokenBBalance = sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner);

      REQUIRE(tokenABalance < uint256_t("9500000000000000000000"));
      REQUIRE(tokenBBalance > uint256_t("9500000000000000000000"));
    }

    SECTION("swapTokensForExactTokens") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(std::string("testSwapTokensForExactTokens"));

      Address tokenA = sdk.deployContract<ERC20>(std::string("TokenA"), std::string("TKNA"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address tokenB = sdk.deployContract<ERC20>(std::string("TokenB"), std::string("TKNB"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address wrapped = sdk.deployContract<NativeWrapper>(std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;

      sdk.callFunction(factory, &DEXV2Factory::createPair, tokenA, tokenB);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);

      sdk.callFunction(tokenA, &ERC20::approve, router, uint256_t("10000000000000000000000"));
      sdk.callFunction(tokenB, &ERC20::approve, router, uint256_t("10000000000000000000000"));

      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;
      sdk.callFunction(router, &DEXV2Router02::addLiquidity,
        tokenA, tokenB, uint256_t("500000000000000000000"), uint256_t("500000000000000000000"), uint256_t(0), uint256_t(0), owner, deadline);
      std::vector<Address> path = {tokenA, tokenB};
      sdk.callFunction(router, &DEXV2Router02::swapTokensForExactTokens,
        uint256_t("1000000000000000000"), uint256_t("2000000000000000000"), path, owner, deadline);

      uint256_t tokenABalance = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      uint256_t tokenBBalance = sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner);

      REQUIRE(tokenABalance < uint256_t("9500000000000000000000"));
      REQUIRE(tokenBBalance > uint256_t("9500000000000000000000"));
    }
    SECTION("swapExactNativeForTokens") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(std::string("testSwapExactNativeForTokens"));

      Address token = sdk.deployContract<ERC20>(std::string("Token"), std::string("TKN"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address wrapped = sdk.deployContract<NativeWrapper>(std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;

      sdk.callFunction(factory, &DEXV2Factory::createPair, token, wrapped);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, token, wrapped);

      // Approve token
      sdk.callFunction(token, &ERC20::approve, router, uint256_t("10000000000000000000000"));

      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;

      sdk.callFunction(router, uint256_t("100000000000000000000"), &DEXV2Router02::addLiquidityNative,
        token, uint256_t("500000000000000000000"), uint256_t(0), uint256_t(0), owner, deadline);

      std::vector<Address> path = {wrapped, token};

      sdk.callFunction(router, uint256_t("1000000000000000000"), &DEXV2Router02::swapExactNativeForTokens,
        uint256_t(0), path, owner, deadline);

      uint256_t tokenBalance = sdk.callViewFunction(token, &ERC20::balanceOf, owner);
      REQUIRE(tokenBalance > uint256_t("9500000000000000000000"));
    }

    SECTION("swapTokensForExactNative") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(std::string("testSwapTokensForExactNative"));

      Address token = sdk.deployContract<ERC20>(std::string("Token"), std::string("TKN"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address wrapped = sdk.deployContract<NativeWrapper>(std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;

      sdk.callFunction(factory, &DEXV2Factory::createPair, token, wrapped);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, token, wrapped);

      sdk.callFunction(token, &ERC20::approve, router, uint256_t("10000000000000000000000"));

      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;

      sdk.callFunction(router, uint256_t("100000000000000000000"), &DEXV2Router02::addLiquidityNative,
        token, uint256_t("500000000000000000000"), uint256_t(0), uint256_t(0), owner, deadline);

      std::vector<Address> path = {token, wrapped};

      sdk.callFunction(router, &DEXV2Router02::swapTokensForExactNative,
        uint256_t("1000000000000000000"), uint256_t("6000000000000000000"), path, owner, deadline);

      uint256_t nativeBalance = sdk.getNativeBalance(owner);
      REQUIRE(nativeBalance > uint256_t("900000000000000000000"));
    }

    SECTION("swapExactTokensForNative") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(std::string("testSwapExactTokensForNative"));

      Address token = sdk.deployContract<ERC20>(std::string("Token"), std::string("TKN"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address wrapped = sdk.deployContract<NativeWrapper>(std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;

      sdk.callFunction(factory, &DEXV2Factory::createPair, token, wrapped);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, token, wrapped);

      sdk.callFunction(token, &ERC20::approve, router, uint256_t("10000000000000000000000"));

      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;
      auto balBefore = sdk.getNativeBalance(owner);
      auto addLiqTx = sdk.callFunction(router, uint256_t("100000000000000000000"), &DEXV2Router02::addLiquidityNative,
        token, uint256_t("500000000000000000000"), uint256_t(0), uint256_t(0), owner, deadline);

      auto txInfo = sdk.getTx(addLiqTx);
      auto tx = *txInfo.txBlockPtr;
      auto txExtraData = sdk.getStorage().getTxAdditionalData(addLiqTx);
      uint256_t gasUsed = txExtraData->gasUsed * tx.getMaxFeePerGas();

      // Check user balance
      REQUIRE(sdk.callViewFunction(token, &ERC20::balanceOf, owner) == uint256_t("9500000000000000000000"));
      REQUIRE(sdk.getNativeBalance(owner) == balBefore - gasUsed - uint256_t("100000000000000000000"));

      std::vector<Address> path = {token, wrapped};

      sdk.callFunction(router, &DEXV2Router02::swapExactTokensForNative,
        uint256_t("1000000000000000000"), uint256_t(0), path, owner, deadline);

      uint256_t nativeBalance = sdk.getNativeBalance(owner);
      REQUIRE(nativeBalance > uint256_t("900000000000000000000"));
    }

    SECTION("swapExactTokensForNative with EVM Native Wrapper") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(std::string("testSwapExactTokensForNative"));

      Address token = sdk.deployContract<ERC20>(std::string("Token"), std::string("TKN"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address wrapped = sdk.deployBytecode(nativeWrapperBytecode);
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;

      sdk.callFunction(factory, &DEXV2Factory::createPair, token, wrapped);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, token, wrapped);

      sdk.callFunction(token, &ERC20::approve, router, uint256_t("10000000000000000000000"));

      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;
      auto balBefore = sdk.getNativeBalance(owner);
      auto addLiqTx = sdk.callFunction(router, uint256_t("100000000000000000000"), &DEXV2Router02::addLiquidityNative,
        token, uint256_t("500000000000000000000"), uint256_t(0), uint256_t(0), owner, deadline);

      auto txInfo = sdk.getTx(addLiqTx);
      auto tx = *txInfo.txBlockPtr;
      auto txExtraData = sdk.getStorage().getTxAdditionalData(addLiqTx);
      uint256_t gasUsed = txExtraData->gasUsed * tx.getMaxFeePerGas();

      // Check user balance
      REQUIRE(sdk.callViewFunction(token, &ERC20::balanceOf, owner) == uint256_t("9500000000000000000000"));
      REQUIRE(sdk.getNativeBalance(owner) == balBefore - gasUsed - uint256_t("100000000000000000000"));

      std::vector<Address> path = {token, wrapped};

      sdk.callFunction(router, &DEXV2Router02::swapExactTokensForNative,
        uint256_t("1000000000000000000"), uint256_t(0), path, owner, deadline);

      uint256_t nativeBalance = sdk.getNativeBalance(owner);
      REQUIRE(nativeBalance > uint256_t("900000000000000000000"));
    }

    SECTION("swapTokensForExactNative with EVM Native Wrapper") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(std::string("testSwapExactTokensForNative"));

      Address token = sdk.deployContract<ERC20>(std::string("Token"), std::string("TKN"), uint8_t(18), uint256_t("10000000000000000000000"));
      Address wrapped = sdk.deployBytecode(nativeWrapperBytecode);
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;

      sdk.callFunction(factory, &DEXV2Factory::createPair, token, wrapped);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, token, wrapped);

      sdk.callFunction(token, &ERC20::approve, router, uint256_t("10000000000000000000000"));

      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;
      auto balBefore = sdk.getNativeBalance(owner);
      auto addLiqTx = sdk.callFunction(router, uint256_t("100000000000000000000"), &DEXV2Router02::addLiquidityNative,
        token, uint256_t("500000000000000000000"), uint256_t(0), uint256_t(0), owner, deadline);

      auto txInfo = sdk.getTx(addLiqTx);
      auto tx = *txInfo.txBlockPtr;
      auto txExtraData = sdk.getStorage().getTxAdditionalData(addLiqTx);
      uint256_t gasUsed = txExtraData->gasUsed * tx.getMaxFeePerGas();

      // Check user balance
      REQUIRE(sdk.callViewFunction(token, &ERC20::balanceOf, owner) == uint256_t("9500000000000000000000"));
      REQUIRE(sdk.getNativeBalance(owner) == balBefore - gasUsed - uint256_t("100000000000000000000"));

      std::vector<Address> path = {token, wrapped};

      sdk.callFunction(router, &DEXV2Router02::swapTokensForExactNative,
        uint256_t("1000000000000000000"), uint256_t("6000000000000000000"), path, owner, deadline);

      uint256_t nativeBalance = sdk.getNativeBalance(owner);
      REQUIRE(nativeBalance > uint256_t("900000000000000000000"));
    }
  }

  namespace {

    struct OutputGuardContext {
      Address token0;
      Address token1;
      Address pair;
      Address recipient;
    };

    OutputGuardContext deployOutputGuardPair(SDKTestSuite& sdk, const std::string& label) {
      OutputGuardContext context;
      context.token0 = sdk.deployContract<ERC20>(
        label + "Token0", std::string("OGT0"), uint8_t(18), uint256_t("1000000000000000000000000")
      );
      context.token1 = sdk.deployContract<ERC20>(
        label + "Token1", std::string("OGT1"), uint8_t(18), uint256_t("1000000000000000000000000")
      );
      context.pair = sdk.deployContract<DEXV2Pair>();
      sdk.callFunction(context.pair, &DEXV2Pair::initialize, context.token0, context.token1);
      context.token0 = sdk.callViewFunction(context.pair, &DEXV2Pair::token0);
      context.token1 = sdk.callViewFunction(context.pair, &DEXV2Pair::token1);
      context.recipient = Address(bytes::hex("0x00000000000000000000000000000000000000aa"));
      return context;
    }

    void seedOutputGuardReserves(
      SDKTestSuite& sdk, const OutputGuardContext& context,
      const uint256_t& reserve0, const uint256_t& reserve1
    ) {
      if (reserve0 > uint256_t(0)) sdk.callFunction(context.token0, &ERC20::transfer, context.pair, reserve0);
      if (reserve1 > uint256_t(0)) sdk.callFunction(context.token1, &ERC20::transfer, context.pair, reserve1);
      sdk.callFunction(context.pair, &DEXV2Pair::sync);
    }

    void donateOutputGuardToken(SDKTestSuite& sdk, const Address& token, const Address& pair, const uint256_t& amount) {
      sdk.callFunction(token, &ERC20::transfer, pair, amount);
    }

    struct OutputGuardSwapOutcome {
      Hash hash;
      bool succeeded;
      uint64_t gasUsed;
    };

    OutputGuardSwapOutcome executeOutputGuardSwap(
      SDKTestSuite& sdk, const Address& pair,
      const uint256_t& amount0Out, const uint256_t& amount1Out, const Address& to
    ) {
      OutputGuardSwapOutcome outcome;
      outcome.hash = sdk.callFunction(pair, &DEXV2Pair::swap, amount0Out, amount1Out, to);
      auto txData = sdk.getStorage().getTxAdditionalData(outcome.hash);
      REQUIRE(txData.has_value());
      outcome.succeeded = txData->succeeded;
      outcome.gasUsed = txData->gasUsed;
      return outcome;
    }

    std::tuple<uint256_t, uint256_t, uint256_t> outputGuardReserves(SDKTestSuite& sdk, const Address& pair) {
      return sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
    }

    void requireOutputGuardRejection(
      SDKTestSuite& sdk, const OutputGuardContext& context,
      const uint256_t& amount0Out, const uint256_t& amount1Out,
      const uint256_t& expectedBalance0, const uint256_t& expectedBalance1,
      const uint256_t& expectedReserve0, const uint256_t& expectedReserve1
    ) {
      uint256_t recipient0Before = sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient);
      uint256_t recipient1Before = sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient);
      Address owner = sdk.getChainOwnerAccount().address;
      uint64_t nonceBefore = sdk.getNativeNonce(owner);
      uint256_t nativeBefore = sdk.getNativeBalance(owner);
      // This harness surfaces a rejected native contract execution as a thrown
      // exception from sdk.callFunction (the established REQUIRE_THROWS idiom in
      // throwtest.cpp and erc20.cpp). The pair guard must therefore reject with
      // its own reason before either output transfer is attempted.
      bool rejected = false;
      std::string rejection;
      try {
        sdk.callFunction(context.pair, &DEXV2Pair::swap, amount0Out, amount1Out, context.recipient);
      } catch (const std::exception& e) {
        rejected = true;
        rejection = e.what();
      }
      uint64_t nonceAfter = sdk.getNativeNonce(owner);
      uint256_t nativeAfter = sdk.getNativeBalance(owner);
      REQUIRE(rejected);
      REQUIRE(rejection.find("DEXV2Pair: INSUFFICIENT_LIQUIDITY") != std::string::npos);
      // The guard runs before either output transfer, so the pair and recipient
      // token state must equal the pre-swap snapshot exactly.
      //
      // Harness limitation (recorded, not hidden): this rejection is
      // pre-inclusion. SDKTestSuite::createNewTx() calls State::estimateGas()
      // before it signs or submits a TxBlock; the gas simulation runs the
      // message in a throwaway ExecutionContext and rethrows the native failure
      // as VMExecutionError. The rejected message therefore never becomes a
      // transaction, so it cannot consume an outer nonce, debit a fee, persist
      // an event or call trace, or settle anything. Assert exact equality
      // instead of a permissive delta so any accidental inclusion/settlement,
      // or any mutation of the outer account, fails this oracle. Legitimate
      // outer settlement for an included message is covered separately by the
      // exact nonce increment asserted on the successful swap control.
      CAPTURE(nonceBefore, nonceAfter, nativeBefore, nativeAfter);
      REQUIRE(nonceAfter == nonceBefore);
      REQUIRE(nativeAfter == nativeBefore);
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair) == expectedBalance0);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair) == expectedBalance1);
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient) == recipient0Before);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient) == recipient1Before);
      std::tuple<uint256_t, uint256_t, uint256_t> reserves = outputGuardReserves(sdk, context.pair);
      REQUIRE(std::get<0>(reserves) == expectedReserve0);
      REQUIRE(std::get<1>(reserves) == expectedReserve1);
    }

    // Minimal EVM contract whose runtime is PUSH0 PUSH0 REVERT (0x5f5ffd).
    // The init code copies those three bytes to memory and returns them. It is a
    // token-call sentinel: any call to it fails, so if a swap reaches
    // _safeTransfer the surfaced failure cannot be the pair's own
    // INSUFFICIENT_LIQUIDITY guard reason.
    Address deployOutputGuardSentinel(SDKTestSuite& sdk) {
      return sdk.deployBytecode(Hex::toBytes("0x6003600c60003960036000f35f5ffd"));
    }

    // Re-points the pair's token0/token1 at sentinel contracts after the real
    // ERC20 reserves were seeded and synced. initialize() only requires the
    // caller to equal factory_, which is the chain owner in this harness, so the
    // stored reserves stay at their seeded values while every token call fails.
    void armOutputGuardSentinels(
      SDKTestSuite& sdk, const Address& pair,
      const Address& sentinel0, const Address& sentinel1
    ) {
      sdk.callFunction(pair, &DEXV2Pair::initialize, sentinel0, sentinel1);
      REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::token0) == sentinel0);
      REQUIRE(sdk.callViewFunction(pair, &DEXV2Pair::token1) == sentinel1);
    }

    // Seed real ERC20 reserves first, then re-point the pair at reverting
    // sentinels. The stored reserves stay at their seeded values, so the output
    // guard still evaluates them while every token call is guaranteed to fail.
    void seedAndArmOutputGuardSentinels(
      SDKTestSuite& sdk, OutputGuardContext& context,
      const uint256_t& reserve0, const uint256_t& reserve1
    ) {
      seedOutputGuardReserves(sdk, context, reserve0, reserve1);
      Address sentinel0 = deployOutputGuardSentinel(sdk);
      Address sentinel1 = deployOutputGuardSentinel(sdk);
      armOutputGuardSentinels(sdk, context.pair, sentinel0, sentinel1);
    }

    // Invalid-output oracle against sentinel tokens. The exact guard reason is
    // the sentinel oracle: if either output transfer were attempted, the call
    // would surface an EVM revert instead of the pair's INSUFFICIENT_LIQUIDITY.
    void requireOutputGuardSentinelRejection(
      SDKTestSuite& sdk, const Address& pair,
      const uint256_t& amount0Out, const uint256_t& amount1Out,
      const uint256_t& expectedReserve0, const uint256_t& expectedReserve1
    ) {
      std::tuple<uint256_t, uint256_t, uint256_t> before = outputGuardReserves(sdk, pair);
      Address recipient(bytes::hex("0x00000000000000000000000000000000000000aa"));
      bool rejected = false;
      std::string rejection;
      try {
        sdk.callFunction(pair, &DEXV2Pair::swap, amount0Out, amount1Out, recipient);
      } catch (const std::exception& e) {
        rejected = true;
        rejection = e.what();
      }
      REQUIRE(rejected);
      REQUIRE(rejection.find("DEXV2Pair: INSUFFICIENT_LIQUIDITY") != std::string::npos);
      std::tuple<uint256_t, uint256_t, uint256_t> after = outputGuardReserves(sdk, pair);
      REQUIRE(std::get<0>(after) == expectedReserve0);
      REQUIRE(std::get<1>(after) == expectedReserve1);
      REQUIRE(std::get<2>(after) == std::get<2>(before));
    }
  }

  // Registered DEX create-initialize-later-fail route. The pair is created and
  // initialized inside one native message, reserves are seeded, and a later
  // message fails its output guard. The failed frame must leave canonical
  // lookup, balances, supply and reserves exactly at the pre-failure snapshot,
  // and the same created pair must remain usable by a subsequent swap.
  TEST_CASE("DEXV2 created pair keeps exact state after a later failing swap", "[integration][contract][dexv2][native-rollback-lifetime-dex]") {
    SECTION("create-initialize-later-fail leaves canonical state intact") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testRollbackLifetimeDexCreateFail");
      Address factory = sdk.deployContract<DEXV2Factory>(sdk.getChainOwnerAccount().address);
      OutputGuardContext context;
      context.token0 = sdk.deployContract<ERC20>(
        std::string("RollbackLifetimeToken0"), std::string("RLT0"), uint8_t(18), uint256_t("1000000000000000000000000")
      );
      context.token1 = sdk.deployContract<ERC20>(
        std::string("RollbackLifetimeToken1"), std::string("RLT1"), uint8_t(18), uint256_t("1000000000000000000000000")
      );
      // Create + initialize the pair inside a single native message.
      sdk.callFunction(factory, &DEXV2Factory::createPair, context.token0, context.token1);
      context.pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, context.token0, context.token1);
      REQUIRE(context.pair != Address());
      // Canonical token order is owned by the pair itself.
      context.token0 = sdk.callViewFunction(context.pair, &DEXV2Pair::token0);
      context.token1 = sdk.callViewFunction(context.pair, &DEXV2Pair::token1);
      context.recipient = Address(bytes::hex("0x00000000000000000000000000000000000000aa"));
      const uint256_t reserves("2000");
      seedOutputGuardReserves(sdk, context, reserves, reserves);

      // Full pre-failure snapshot.
      std::tuple<uint256_t, uint256_t, uint256_t> preReserves = outputGuardReserves(sdk, context.pair);
      uint256_t prePair0 = sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair);
      uint256_t prePair1 = sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair);
      uint256_t preRecipient0 = sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient);
      uint256_t preRecipient1 = sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient);
      uint256_t preSupply0 = sdk.callViewFunction(context.token0, &ERC20::totalSupply);
      uint256_t preSupply1 = sdk.callViewFunction(context.token1, &ERC20::totalSupply);
      // Allowances, canonical state/dump keys, persisted events and the
      // positive call-trace control are part of the same snapshot. The route
      // emits no events and moves no allowance, so the no-event/no-allowance
      // invariants below are asserted explicitly rather than omitted.
      uint256_t preAllowanceRecipient0 = sdk.callViewFunction(context.token0, &ERC20::allowance, context.recipient, context.pair);
      uint256_t preAllowanceRecipient1 = sdk.callViewFunction(context.token1, &ERC20::allowance, context.recipient, context.pair);
      uint256_t preAllowancePair0 = sdk.callViewFunction(context.token0, &ERC20::allowance, context.pair, context.recipient);
      uint256_t preAllowancePair1 = sdk.callViewFunction(context.token1, &ERC20::allowance, context.pair, context.recipient);
      const auto preCppContracts = sdk.getState().getCppContracts();
      const auto preEvmContracts = sdk.getState().getEvmContracts();
      const Bytes prePairCode = sdk.getState().getContractCode(context.pair);
      REQUIRE_FALSE(prePairCode.empty());
      const std::size_t preEventRows = sdk.getStorage().events().getEvents({}, 10000).size();
      Address preOwner = sdk.getChainOwnerAccount().address;
      uint64_t preNonce = sdk.getNativeNonce(preOwner);
      uint256_t preNativeBalance = sdk.getNativeBalance(preOwner);

      // Later failing message: equality output violates the reserve guard.
      requireOutputGuardRejection(sdk, context, reserves, uint256_t(0), reserves, reserves, reserves, reserves);

      // Exact post-failure state: the failed frame rolled back completely.
      std::tuple<uint256_t, uint256_t, uint256_t> postReserves = outputGuardReserves(sdk, context.pair);
      REQUIRE(std::get<0>(postReserves) == std::get<0>(preReserves));
      REQUIRE(std::get<1>(postReserves) == std::get<1>(preReserves));
      REQUIRE(std::get<2>(postReserves) == std::get<2>(preReserves));
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair) == prePair0);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair) == prePair1);
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient) == preRecipient0);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient) == preRecipient1);
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::totalSupply) == preSupply0);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::totalSupply) == preSupply1);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::getPair, context.token0, context.token1) == context.pair);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::allPairsLength) == 1);
      // Allowances are byte-identical across the failed message.
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::allowance, context.recipient, context.pair) == preAllowanceRecipient0);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::allowance, context.recipient, context.pair) == preAllowanceRecipient1);
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::allowance, context.pair, context.recipient) == preAllowancePair0);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::allowance, context.pair, context.recipient) == preAllowancePair1);
      // Canonical state and dump/snapshot keys are unchanged: the created pair
      // remains present with identical code and no stale or dropped entry.
      REQUIRE(sdk.getState().getCppContracts() == preCppContracts);
      REQUIRE(sdk.getState().getEvmContracts() == preEvmContracts);
      REQUIRE(sdk.getState().getContractCode(context.pair) == prePairCode);
      // The failed message persisted no event rows (revert discards them).
      REQUIRE(sdk.getStorage().events().getEvents({}, 10000).size() == preEventRows);
      uint64_t postNonce = sdk.getNativeNonce(preOwner);
      // The failed message is rejected pre-inclusion (see
      // requireOutputGuardRejection above), so the outer account must be
      // byte-identical: no nonce consumed and no native fee debited. Exact
      // equality makes an erroneous outer settlement rollback or a partial
      // include observable instead of accepting both outcomes.
      REQUIRE(postNonce == preNonce);
      REQUIRE(sdk.getNativeBalance(preOwner) == preNativeBalance);

      // Success control: the same created pair is still canonical and usable.
      // DEXV2Pair::swap pays the token0 output first and then requires the
      // token1 balance to have grown past the stored reserve, so an un-funded
      // swap would legitimately revert with INSUFFICIENT_INPUT_AMOUNT and prove
      // nothing about the created pair. Donate the token1 input first, exactly
      // like the ordinary valid-swap control below.
      const uint256_t swapIn("1000");
      const uint256_t swapOut("100");
      donateOutputGuardToken(sdk, context.token1, context.pair, swapIn);
      uint64_t successNonceBefore = sdk.getNativeNonce(preOwner);
      const Hash swapTx = sdk.callFunction(context.pair, &DEXV2Pair::swap, swapOut, uint256_t(0), context.recipient);
      // Legitimate outer settlement control: unlike the pre-inclusion guard
      // rejection, this included message consumes exactly one outer nonce.
      REQUIRE(sdk.getNativeNonce(preOwner) == successNonceBefore + 1);
      // Positive trace control: the committed route persists a call trace.
      // The failed route above cannot leave a trace row to compare: it was
      // rejected inside State::estimateGas() before a TxBlock/hash existed, and
      // Storage exposes only keyed getCallTrace(hash), with no trace
      // enumeration. Its trace absence is therefore structural (the message was
      // never included) and is bounded by the exact nonce/balance equality and
      // unchanged canonical/event state asserted above.
      REQUIRE(sdk.getStorage().getCallTrace(swapTx).has_value());
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient) == preRecipient0 + swapOut);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient) == preRecipient1);
      std::tuple<uint256_t, uint256_t, uint256_t> settled = outputGuardReserves(sdk, context.pair);
      REQUIRE(std::get<0>(settled) == std::get<0>(preReserves) - swapOut);
      REQUIRE(std::get<1>(settled) == std::get<1>(preReserves) + swapIn);
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair) == prePair0 - swapOut);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair) == prePair1 + swapIn);
    }
  }

  TEST_CASE("DEXV2 Pair independent output reserve guards", "[integration][contract][dexv2][dexv2pair][output-reserve-guard]") {
    const uint256_t reserves("2000");
    const uint256_t hugeOutput("5192296858534827628530496329220096");

    SECTION("Equality on token0 with donated input rejects before transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardEquality0");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardEquality0");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      donateOutputGuardToken(sdk, context.token0, context.pair, uint256_t("2007"));
      requireOutputGuardRejection(sdk, context, reserves, uint256_t(0), uint256_t("4007"), reserves, reserves, reserves);
    }

    SECTION("Equality on token1 with donated input rejects before transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardEquality1");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardEquality1");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      donateOutputGuardToken(sdk, context.token1, context.pair, uint256_t("2007"));
      requireOutputGuardRejection(sdk, context, uint256_t(0), reserves, reserves, uint256_t("4007"), reserves, reserves);
    }

    SECTION("Greater-than token0 output rejects before transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardGreater0");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardGreater0");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      requireOutputGuardRejection(sdk, context, uint256_t("2001"), uint256_t(0), reserves, reserves, reserves, reserves);
    }

    SECTION("Greater-than token1 output rejects before transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardGreater1");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardGreater1");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      requireOutputGuardRejection(sdk, context, uint256_t(0), uint256_t("2001"), reserves, reserves, reserves, reserves);
    }

    SECTION("Huge-width token0 output is not narrowed past the guard") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardHuge0");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardHuge0");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      requireOutputGuardRejection(sdk, context, hugeOutput, uint256_t(0), reserves, reserves, reserves, reserves);
    }

    SECTION("Huge-width token1 output is not narrowed past the guard") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardHuge1");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardHuge1");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      requireOutputGuardRejection(sdk, context, uint256_t(0), hugeOutput, reserves, reserves, reserves, reserves);
    }

    SECTION("Both outputs at reserve are rejected") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardBothInvalid");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardBothInvalid");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      requireOutputGuardRejection(sdk, context, reserves, reserves, reserves, reserves, reserves, reserves);
    }

    SECTION("Zero token0 reserve rejects even a zero token0 output") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardZeroReserve0");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardZeroReserve0");
      seedOutputGuardReserves(sdk, context, uint256_t(0), reserves);
      requireOutputGuardRejection(sdk, context, uint256_t(0), uint256_t("1"), uint256_t(0), reserves, uint256_t(0), reserves);
    }

    SECTION("Zero token1 reserve rejects even a zero token1 output") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardZeroReserve1");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardZeroReserve1");
      seedOutputGuardReserves(sdk, context, reserves, uint256_t(0));
      requireOutputGuardRejection(sdk, context, uint256_t("1"), uint256_t(0), reserves, uint256_t(0), reserves, uint256_t(0));
    }

    SECTION("Valid direct swap below reserves settles exactly") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardDirectPositive");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardDirectPositive");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      donateOutputGuardToken(sdk, context.token0, context.pair, uint256_t("1000"));
      Address owner = sdk.getChainOwnerAccount().address;
      uint64_t nonceBefore = sdk.getNativeNonce(owner);
      // A successful below-reserve swap must not throw; the exact pair/token/K
      // state below is the oracle. Outer inclusion consumes one nonce.
      sdk.callFunction(context.pair, &DEXV2Pair::swap, uint256_t(0), uint256_t("500"), context.recipient);
      REQUIRE(sdk.getNativeNonce(owner) == nonceBefore + 1);
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair) == uint256_t("3000"));
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair) == uint256_t("1500"));
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient) == uint256_t("500"));
      std::tuple<uint256_t, uint256_t, uint256_t> post = outputGuardReserves(sdk, context.pair);
      REQUIRE(std::get<0>(post) == uint256_t("3000"));
      REQUIRE(std::get<1>(post) == uint256_t("1500"));
      REQUIRE(std::get<0>(post) * std::get<1>(post) == uint256_t("4500000"));
    }

    SECTION("Ordinary router swap below reserves settles exactly") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardRouterPositive");
      Address tokenA = sdk.deployContract<ERC20>(
        std::string("OutputGuardRouterA"), std::string("OGRA"), uint8_t(18), uint256_t("1000000")
      );
      Address tokenB = sdk.deployContract<ERC20>(
        std::string("OutputGuardRouterB"), std::string("OGRB"), uint8_t(18), uint256_t("1000000")
      );
      Address wrapped = sdk.deployContract<NativeWrapper>(std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18));
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;
      sdk.callFunction(factory, &DEXV2Factory::createPair, tokenA, tokenB);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);
      Address pairToken0 = sdk.callViewFunction(pair, &DEXV2Pair::token0);
      Address pairToken1 = sdk.callViewFunction(pair, &DEXV2Pair::token1);
      sdk.callFunction(pairToken0, &ERC20::approve, router, uint256_t("1000000"));
      sdk.callFunction(pairToken1, &ERC20::approve, router, uint256_t("1000000"));
      uint256_t deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;
      // MINIMUM_LIQUIDITY is permanently locked, so the seed must be large
      // enough that sqrt(amount0 * amount1) > MINIMUM_LIQUIDITY. A 1000/1000
      // seed mints zero liquidity and reverts in mint before any swap.
      sdk.callFunction(router, &DEXV2Router02::addLiquidity,
        pairToken0, pairToken1, uint256_t("10000"), uint256_t("10000"),
        uint256_t(0), uint256_t(0), owner, deadline);
      std::tuple<uint256_t, uint256_t, uint256_t> seeded = outputGuardReserves(sdk, pair);
      REQUIRE(std::get<0>(seeded) == uint256_t("10000"));
      REQUIRE(std::get<1>(seeded) == uint256_t("10000"));
      std::vector<Address> path = {pairToken0, pairToken1};
      uint64_t nonceBefore = sdk.getNativeNonce(owner);
      // An ordinary router swap must not throw; the exact pair/token/K state
      // below is the oracle. Outer inclusion consumes one nonce.
      sdk.callFunction(router, &DEXV2Router02::swapExactTokensForTokens,
        uint256_t("100"), uint256_t(0), path, owner, deadline);
      REQUIRE(sdk.getNativeNonce(owner) == nonceBefore + 1);
      REQUIRE(sdk.callViewFunction(pairToken0, &ERC20::balanceOf, owner) == uint256_t("989900"));
      REQUIRE(sdk.callViewFunction(pairToken1, &ERC20::balanceOf, owner) == uint256_t("990098"));
      REQUIRE(sdk.callViewFunction(pairToken0, &ERC20::balanceOf, pair) == uint256_t("10100"));
      REQUIRE(sdk.callViewFunction(pairToken1, &ERC20::balanceOf, pair) == uint256_t("9902"));
      std::tuple<uint256_t, uint256_t, uint256_t> post = outputGuardReserves(sdk, pair);
      REQUIRE(std::get<0>(post) == uint256_t("10100"));
      REQUIRE(std::get<1>(post) == uint256_t("9902"));
      REQUIRE(std::get<0>(post) * std::get<1>(post) == uint256_t("100010200"));
    }

    SECTION("Later K failure rolls back pair balances and reserves") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardKFailure");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardKFailure");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      donateOutputGuardToken(sdk, context.token0, context.pair, uint256_t("1"));
      uint256_t recipientBefore = sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient);
      // The later K invariant failure must not settle. Depending on whether the
      // rejection is reported as a thrown execution error or as an included-but-
      // reverted transaction, accept either signal and then assert full rollback.
      bool reverted = false;
      try {
        OutputGuardSwapOutcome outcome = executeOutputGuardSwap(
          sdk, context.pair, uint256_t(0), uint256_t("500"), context.recipient
        );
        reverted = !outcome.succeeded;
      } catch (const std::exception&) {
        reverted = true;
      }
      REQUIRE(reverted);
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair) == uint256_t("2001"));
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair) == uint256_t("2000"));
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient) == recipientBefore);
      std::tuple<uint256_t, uint256_t, uint256_t> post = outputGuardReserves(sdk, context.pair);
      REQUIRE(std::get<0>(post) == reserves);
      REQUIRE(std::get<1>(post) == reserves);
    }

    SECTION("Donated-input equality fixture is characterized as reject-or-settle") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardEqualityBranch");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardEqualityBranch");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      donateOutputGuardToken(sdk, context.token0, context.pair, uint256_t("2007"));
      Address owner = sdk.getChainOwnerAccount().address;
      uint64_t nonceBefore = sdk.getNativeNonce(owner);
      uint256_t nativeBefore = sdk.getNativeBalance(owner);
      uint256_t recipient0Before = sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient);
      uint256_t recipient1Before = sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient);
      // This fixture deliberately has two legitimate outcomes across revisions:
      // the fixed router rejects it, while the old conjunctive guard settles it. Both
      // branches are pinned to exact observable state so the characterization
      // passes on either revision and never silently accepts a third outcome.
      bool rejected = false;
      std::string rejection;
      try {
        sdk.callFunction(context.pair, &DEXV2Pair::swap, reserves, uint256_t(0), context.recipient);
      } catch (const std::exception& e) {
        rejected = true;
        rejection = e.what();
      }
      uint64_t nonceAfter = sdk.getNativeNonce(owner);
      uint256_t nativeAfter = sdk.getNativeBalance(owner);
      CAPTURE(nonceBefore, nonceAfter);
      REQUIRE(nativeAfter <= nativeBefore);
      if (rejected) {
        REQUIRE(rejection.find("DEXV2Pair: INSUFFICIENT_LIQUIDITY") != std::string::npos);
        REQUIRE((nonceAfter == nonceBefore || nonceAfter == nonceBefore + 1));
        REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair) == uint256_t("4007"));
        REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair) == reserves);
        REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient) == recipient0Before);
        REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient) == recipient1Before);
        std::tuple<uint256_t, uint256_t, uint256_t> pre = outputGuardReserves(sdk, context.pair);
        REQUIRE(std::get<0>(pre) == reserves);
        REQUIRE(std::get<1>(pre) == reserves);
      } else {
        REQUIRE(nonceAfter == nonceBefore + 1);
        REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient) == recipient0Before + reserves);
        REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient) == recipient1Before);
        REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair) == uint256_t("2007"));
        REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair) == reserves);
        std::tuple<uint256_t, uint256_t, uint256_t> settled = outputGuardReserves(sdk, context.pair);
        REQUIRE(std::get<0>(settled) == uint256_t("2007"));
        REQUIRE(std::get<1>(settled) == reserves);
        REQUIRE(std::get<0>(settled) * std::get<1>(settled) >= reserves * reserves);
      }
    }

    SECTION("Sentinel token0 equality output never reaches transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelEquality0");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelEquality0");
      seedAndArmOutputGuardSentinels(sdk, context, reserves, reserves);
      requireOutputGuardSentinelRejection(sdk, context.pair, reserves, uint256_t(0), reserves, reserves);
    }

    SECTION("Sentinel token1 equality output never reaches transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelEquality1");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelEquality1");
      seedAndArmOutputGuardSentinels(sdk, context, reserves, reserves);
      requireOutputGuardSentinelRejection(sdk, context.pair, uint256_t(0), reserves, reserves, reserves);
    }

    SECTION("Sentinel token0 greater-than output never reaches transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelGreater0");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelGreater0");
      seedAndArmOutputGuardSentinels(sdk, context, reserves, reserves);
      requireOutputGuardSentinelRejection(sdk, context.pair, uint256_t("2001"), uint256_t(0), reserves, reserves);
    }

    SECTION("Sentinel token1 greater-than output never reaches transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelGreater1");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelGreater1");
      seedAndArmOutputGuardSentinels(sdk, context, reserves, reserves);
      requireOutputGuardSentinelRejection(sdk, context.pair, uint256_t(0), uint256_t("2001"), reserves, reserves);
    }

    SECTION("Sentinel huge-width token0 aliases never reach transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelHuge0");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelHuge0");
      seedAndArmOutputGuardSentinels(sdk, context, reserves, reserves);
      // 2^112+500 narrows to 500, 2^112+1999 narrows to 1999 and 2^256-1
      // narrows to 2^112-1. All would alias a plausible small output if the
      // guard truncated, so each must still be rejected without a token call.
      std::vector<uint256_t> aliases = {
        uint256_t("5192296858534827628530496329220596"),
        uint256_t("5192296858534827628530496329222095"),
        uint256_t("115792089237316195423570985008687907853269984665640564039457584007913129639935")
      };
      for (const uint256_t& alias : aliases) {
        requireOutputGuardSentinelRejection(sdk, context.pair, alias, uint256_t(0), reserves, reserves);
      }
    }

    SECTION("Sentinel huge-width token1 aliases never reach transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelHuge1");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelHuge1");
      seedAndArmOutputGuardSentinels(sdk, context, reserves, reserves);
      std::vector<uint256_t> aliases = {
        uint256_t("5192296858534827628530496329220596"),
        uint256_t("5192296858534827628530496329222095"),
        uint256_t("115792089237316195423570985008687907853269984665640564039457584007913129639935")
      };
      for (const uint256_t& alias : aliases) {
        requireOutputGuardSentinelRejection(sdk, context.pair, uint256_t(0), alias, reserves, reserves);
      }
    }

    SECTION("Sentinel both outputs at reserve never reach transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelBothInvalid");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelBothInvalid");
      seedAndArmOutputGuardSentinels(sdk, context, reserves, reserves);
      requireOutputGuardSentinelRejection(sdk, context.pair, reserves, reserves, reserves, reserves);
    }

    SECTION("Sentinel zero token0 reserve rejects before transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelZeroReserve0");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelZeroReserve0");
      seedAndArmOutputGuardSentinels(sdk, context, uint256_t(0), reserves);
      requireOutputGuardSentinelRejection(sdk, context.pair, uint256_t(0), uint256_t("1"), uint256_t(0), reserves);
    }

    SECTION("Sentinel zero token1 reserve rejects before transfer") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelZeroReserve1");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelZeroReserve1");
      seedAndArmOutputGuardSentinels(sdk, context, reserves, uint256_t(0));
      requireOutputGuardSentinelRejection(sdk, context.pair, uint256_t("1"), uint256_t(0), reserves, uint256_t(0));
    }

    SECTION("Strict boundary token0 output settles below reserve") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardBoundary0");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardBoundary0");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      donateOutputGuardToken(sdk, context.token0, context.pair, uint256_t("2007"));
      Address owner = sdk.getChainOwnerAccount().address;
      uint64_t nonceBefore = sdk.getNativeNonce(owner);
      uint256_t recipient0Before = sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient);
      sdk.callFunction(context.pair, &DEXV2Pair::swap, uint256_t("1999"), uint256_t(0), context.recipient);
      REQUIRE(sdk.getNativeNonce(owner) == nonceBefore + 1);
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient) == recipient0Before + uint256_t("1999"));
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair) == uint256_t("2008"));
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair) == reserves);
      std::tuple<uint256_t, uint256_t, uint256_t> post = outputGuardReserves(sdk, context.pair);
      REQUIRE(std::get<0>(post) == uint256_t("2008"));
      REQUIRE(std::get<1>(post) == reserves);
      REQUIRE(std::get<0>(post) * std::get<1>(post) >= reserves * reserves);
    }

    SECTION("Strict boundary token1 output settles below reserve") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardBoundary1");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardBoundary1");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      donateOutputGuardToken(sdk, context.token1, context.pair, uint256_t("2007"));
      Address owner = sdk.getChainOwnerAccount().address;
      uint64_t nonceBefore = sdk.getNativeNonce(owner);
      uint256_t recipient1Before = sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient);
      sdk.callFunction(context.pair, &DEXV2Pair::swap, uint256_t(0), uint256_t("1999"), context.recipient);
      REQUIRE(sdk.getNativeNonce(owner) == nonceBefore + 1);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient) == recipient1Before + uint256_t("1999"));
      REQUIRE(sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair) == reserves);
      REQUIRE(sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair) == uint256_t("2008"));
      std::tuple<uint256_t, uint256_t, uint256_t> post = outputGuardReserves(sdk, context.pair);
      REQUIRE(std::get<0>(post) == reserves);
      REQUIRE(std::get<1>(post) == uint256_t("2008"));
      REQUIRE(std::get<0>(post) * std::get<1>(post) >= reserves * reserves);
    }

    SECTION("Later sentinel token transfer failure rolls back pair balances and reserves") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testOutputGuardSentinelTransferFailure");
      OutputGuardContext context = deployOutputGuardPair(sdk, "OutputGuardSentinelTransferFailure");
      seedOutputGuardReserves(sdk, context, reserves, reserves);
      Address realToken0 = context.token0;
      Address realToken1 = context.token1;
      Address sentinel0 = deployOutputGuardSentinel(sdk);
      Address sentinel1 = deployOutputGuardSentinel(sdk);
      armOutputGuardSentinels(sdk, context.pair, sentinel0, sentinel1);
      Address owner = sdk.getChainOwnerAccount().address;
      uint64_t nonceBefore = sdk.getNativeNonce(owner);
      uint256_t nativeBefore = sdk.getNativeBalance(owner);
      uint256_t recipient0Before = sdk.callViewFunction(realToken0, &ERC20::balanceOf, context.recipient);
      uint256_t recipient1Before = sdk.callViewFunction(realToken1, &ERC20::balanceOf, context.recipient);
      bool reverted = false;
      std::string failure;
      try {
        OutputGuardSwapOutcome outcome = executeOutputGuardSwap(
          sdk, context.pair, uint256_t(0), uint256_t("500"), context.recipient
        );
        reverted = !outcome.succeeded;
        if (!outcome.succeeded) failure = "included-failed";
      } catch (const std::exception& e) {
        reverted = true;
        failure = e.what();
      }
      uint64_t nonceAfter = sdk.getNativeNonce(owner);
      uint256_t nativeAfter = sdk.getNativeBalance(owner);
      REQUIRE(reverted);
      // This below-reserve swap passes the output guard, so the failure must come
      // from the sentinel token call (or a downstream amount check), never from
      // the guard or the K invariant that the dedicated K case covers.
      REQUIRE(failure.find("DEXV2Pair: INSUFFICIENT_LIQUIDITY") == std::string::npos);
      REQUIRE(failure.find("DEXV2Pair: K") == std::string::npos);
      CAPTURE(nonceBefore, nonceAfter);
      REQUIRE((nonceAfter == nonceBefore || nonceAfter == nonceBefore + 1));
      REQUIRE(nativeAfter <= nativeBefore);
      REQUIRE(sdk.callViewFunction(realToken0, &ERC20::balanceOf, context.pair) == reserves);
      REQUIRE(sdk.callViewFunction(realToken1, &ERC20::balanceOf, context.pair) == reserves);
      REQUIRE(sdk.callViewFunction(realToken0, &ERC20::balanceOf, context.recipient) == recipient0Before);
      REQUIRE(sdk.callViewFunction(realToken1, &ERC20::balanceOf, context.recipient) == recipient1Before);
      std::tuple<uint256_t, uint256_t, uint256_t> post = outputGuardReserves(sdk, context.pair);
      REQUIRE(std::get<0>(post) == reserves);
      REQUIRE(std::get<1>(post) == reserves);
    }
  }

  TEST_CASE("DEXV2Factory fee setter authority", "[integration][contract][dexv2][dexv2factory][fee-auth]") {
    SECTION("Unauthorized callers cannot set fee roles") {
      TestAccount attacker = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2FactoryFeeAuthUnauthorized", {attacker});
      Address owner = sdk.getChainOwnerAccount().address;
      Address factory = sdk.deployContract<DEXV2Factory>(owner);
      Address replacement(bytes::hex("0x1234567890123456789012345678901234567890"));
      uint64_t nonceBefore = sdk.getNativeNonce(attacker.address);
      // The attacker does not occupy feeToSetter_, so neither setter may mutate
      // state. The baseline (which checks nothing) lets both calls succeed.
      REQUIRE_THROWS(sdk.callFunction(factory, attacker, &DEXV2Factory::setFeeTo, replacement));
      REQUIRE_THROWS(sdk.callFunction(factory, attacker, &DEXV2Factory::setFeeToSetter, attacker.address));
      uint64_t nonceAfter = sdk.getNativeNonce(attacker.address);
      CAPTURE(nonceBefore, nonceAfter);
      // A rejected call is either not included or included-but-reverted.
      REQUIRE(nonceAfter >= nonceBefore);
      REQUIRE(nonceAfter <= nonceBefore + 2);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeTo) == Address());
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeToSetter) == owner);
    }

    SECTION("Current fee setter can rotate the role") {
      TestAccount successor = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2FactoryFeeAuthRotation", {successor});
      Address owner = sdk.getChainOwnerAccount().address;
      Address factory = sdk.deployContract<DEXV2Factory>(owner);
      Address feeRecipient(bytes::hex("0x00000000000000000000000000000000000000dd"));
      Address secondRecipient(bytes::hex("0x00000000000000000000000000000000000000ee"));
      // The stored role holder is authorized.
      sdk.callFunction(factory, &DEXV2Factory::setFeeTo, feeRecipient);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeTo) == feeRecipient);
      sdk.callFunction(factory, &DEXV2Factory::setFeeToSetter, successor.address);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeToSetter) == successor.address);
      // Once rotated, the previous holder loses both powers.
      REQUIRE_THROWS(sdk.callFunction(factory, &DEXV2Factory::setFeeTo, Address()));
      REQUIRE_THROWS(sdk.callFunction(factory, &DEXV2Factory::setFeeToSetter, owner));
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeTo) == feeRecipient);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeToSetter) == successor.address);
      // The new holder inherits both powers.
      sdk.callFunction(factory, successor, &DEXV2Factory::setFeeTo, secondRecipient);
      REQUIRE(sdk.callViewFunction(factory, &DEXV2Factory::feeTo) == secondRecipient);
    }

    SECTION("Fee recipient receives LP fees after the fee is enabled") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2FactoryFeeAuthLpFee");
      Address owner = sdk.getChainOwnerAccount().address;
      Address feeRecipient(bytes::hex("0x00000000000000000000000000000000000000dd"));
      Address tokenA = sdk.deployContract<ERC20>(
        std::string("FeeAuthTokenA"), std::string("FATA"), uint8_t(18), uint256_t("1000000")
      );
      Address tokenB = sdk.deployContract<ERC20>(
        std::string("FeeAuthTokenB"), std::string("FATB"), uint8_t(18), uint256_t("1000000")
      );
      Address factory = sdk.deployContract<DEXV2Factory>(owner);
      sdk.callFunction(factory, &DEXV2Factory::setFeeTo, feeRecipient);
      sdk.callFunction(factory, &DEXV2Factory::createPair, tokenA, tokenB);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);
      // Seed the pair. The first mint locks MINIMUM_LIQUIDITY and creates no
      // fee, because kLast is still zero when _mintFee runs.
      sdk.callFunction(tokenA, &ERC20::transfer, pair, uint256_t("10000"));
      sdk.callFunction(tokenB, &ERC20::transfer, pair, uint256_t("10000"));
      sdk.callFunction(pair, &DEXV2Pair::mint, owner);
      REQUIRE(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == uint256_t("9000"));
      REQUIRE(sdk.callViewFunction(pair, &ERC20::balanceOf, feeRecipient) == uint256_t(0));
      // Donate and sync to grow the reserves past kLast, as a swap would.
      sdk.callFunction(tokenA, &ERC20::transfer, pair, uint256_t("1000"));
      sdk.callFunction(tokenB, &ERC20::transfer, pair, uint256_t("1000"));
      sdk.callFunction(pair, &DEXV2Pair::sync);
      // The next mint sees kLast growth, so _mintFee mints to feeTo before the
      // caller's liquidity is computed: 153 fee LP and 923 caller LP.
      sdk.callFunction(tokenA, &ERC20::transfer, pair, uint256_t("1000"));
      sdk.callFunction(tokenB, &ERC20::transfer, pair, uint256_t("1000"));
      sdk.callFunction(pair, &DEXV2Pair::mint, owner);
      REQUIRE(sdk.callViewFunction(pair, &ERC20::balanceOf, feeRecipient) == uint256_t("153"));
      REQUIRE(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == uint256_t("9923"));
      std::tuple<uint256_t, uint256_t, uint256_t> reserves =
        sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
      REQUIRE(std::get<0>(reserves) == uint256_t("12000"));
      REQUIRE(std::get<1>(reserves) == uint256_t("12000"));
    }
  }

  namespace {

    struct NativePathGuardContext {
      Address tokenA;
      Address tokenB;
      Address wrapped;
      Address factory;
      Address router;
      Address pairWrapped;
      Address owner;
      Address recipient;
      uint256_t deadline;
    };

    struct NativePathGuardSnapshot {
      uint256_t ownerNative;
      uint256_t ownerTokenA;
      uint256_t ownerTokenB;
      uint256_t recipientTokenA;
      uint256_t recipientTokenB;
      uint256_t routerTokenA;
      uint256_t routerWrapped;
      uint256_t pairTokenA;
      uint256_t pairWrapped;
      uint256_t reserve0;
      uint256_t reserve1;
      uint256_t wrapperSupply;
      uint64_t nonce;
    };

    NativePathGuardContext deployNativePathGuardContext(SDKTestSuite& sdk) {
      NativePathGuardContext context;
      context.tokenA = sdk.deployContract<ERC20>(
        std::string("NativePathGuardTokenA"), std::string("NGTA"), uint8_t(18),
        uint256_t("1000000000000000000000000")
      );
      context.tokenB = sdk.deployContract<ERC20>(
        std::string("NativePathGuardTokenB"), std::string("NGTB"), uint8_t(18),
        uint256_t("1000000000000000000000000")
      );
      context.wrapped = sdk.deployContract<NativeWrapper>(
        std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18)
      );
      context.factory = sdk.deployContract<DEXV2Factory>(Address());
      context.router = sdk.deployContract<DEXV2Router02>(context.factory, context.wrapped);
      context.owner = sdk.getChainOwnerAccount().address;
      context.recipient = Address(bytes::hex("0x00000000000000000000000000000000000000ab"));
      context.deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;

      sdk.callFunction(context.factory, &DEXV2Factory::createPair, context.tokenA, context.wrapped);
      context.pairWrapped = sdk.callViewFunction(
        context.factory, &DEXV2Factory::getPair, context.tokenA, context.wrapped
      );
      sdk.callFunction(context.factory, &DEXV2Factory::createPair, context.tokenA, context.tokenB);

      sdk.callFunction(
        context.tokenA, &ERC20::approve, context.router, uint256_t("1000000000000000000000000")
      );
      sdk.callFunction(
        context.tokenB, &ERC20::approve, context.router, uint256_t("1000000000000000000000000")
      );

      // Seed both pairs with symmetric 1:1 reserves. DEXV2Library::getReserves
      // returns a pair's raw (reserve0, reserve1) without reordering them for
      // (tokenIn, tokenOut), so only a symmetric pool keeps a two-hop quote
      // independent of the direction in which each hop is taken. That lets the
      // positive control below exercise path admission instead of that
      // unrelated reserve-ordering behavior.
      sdk.callFunction(
        context.router, uint256_t("100000000000000000000"), &DEXV2Router02::addLiquidityNative,
        context.tokenA, uint256_t("100000000000000000000"), uint256_t(0), uint256_t(0),
        context.owner, context.deadline
      );
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.tokenA, context.tokenB,
        uint256_t("100000000000000000000"), uint256_t("100000000000000000000"),
        uint256_t(0), uint256_t(0), context.owner, context.deadline
      );
      return context;
    }

    NativePathGuardSnapshot snapshotNativePathGuard(
      SDKTestSuite& sdk, const NativePathGuardContext& context
    ) {
      NativePathGuardSnapshot snapshot{};
      snapshot.ownerNative = sdk.getNativeBalance(context.owner);
      snapshot.ownerTokenA = sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.owner);
      snapshot.ownerTokenB = sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.owner);
      snapshot.recipientTokenA = sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.recipient);
      snapshot.recipientTokenB = sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.recipient);
      snapshot.routerTokenA = sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.router);
      snapshot.routerWrapped = sdk.callViewFunction(context.wrapped, &ERC20::balanceOf, context.router);
      snapshot.pairTokenA = sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.pairWrapped);
      snapshot.pairWrapped = sdk.callViewFunction(context.wrapped, &ERC20::balanceOf, context.pairWrapped);
      std::tuple<uint256_t, uint256_t, uint256_t> reserves =
        sdk.callViewFunction(context.pairWrapped, &DEXV2Pair::getReserves);
      snapshot.reserve0 = std::get<0>(reserves);
      snapshot.reserve1 = std::get<1>(reserves);
      snapshot.wrapperSupply = sdk.callViewFunction(context.wrapped, &ERC20::totalSupply);
      snapshot.nonce = sdk.getNativeNonce(context.owner);
      return snapshot;
    }

    void requireNativePathGuardInvariant(
      SDKTestSuite& sdk, const NativePathGuardContext& context,
      const NativePathGuardSnapshot& before
    ) {
      const NativePathGuardSnapshot after = snapshotNativePathGuard(sdk, context);
      CAPTURE(before.nonce, after.nonce);
      REQUIRE(after.ownerTokenA == before.ownerTokenA);
      REQUIRE(after.ownerTokenB == before.ownerTokenB);
      REQUIRE(after.recipientTokenA == before.recipientTokenA);
      REQUIRE(after.recipientTokenB == before.recipientTokenB);
      REQUIRE(after.routerTokenA == before.routerTokenA);
      REQUIRE(after.routerWrapped == before.routerWrapped);
      REQUIRE(after.pairTokenA == before.pairTokenA);
      REQUIRE(after.pairWrapped == before.pairWrapped);
      REQUIRE(after.reserve0 == before.reserve0);
      REQUIRE(after.reserve1 == before.reserve1);
      REQUIRE(after.wrapperSupply == before.wrapperSupply);
      REQUIRE(after.nonce >= before.nonce);
      REQUIRE(after.nonce <= before.nonce + 1);
      REQUIRE(after.ownerNative <= before.ownerNative);
    }

    template <typename Invoke>
    void requireNativePathGuardRejection(
      SDKTestSuite& sdk, const NativePathGuardContext& context,
      const std::string& expected, Invoke&& invoke
    ) {
      const NativePathGuardSnapshot before = snapshotNativePathGuard(sdk, context);
      bool rejected = false;
      std::string rejection;
      try {
        invoke();
      } catch (const std::exception& e) {
        rejected = true;
        rejection = e.what();
      }
      CAPTURE(expected, rejection);
      REQUIRE(rejected);
      REQUIRE(rejection.find(expected) != std::string::npos);
      requireNativePathGuardInvariant(sdk, context, before);
    }

    template <typename Method, typename... Args>
    Bytes nativePathGuardPackedInput(
      SDKTestSuite& sdk, const Address& from, const Address& to, const uint256_t& value,
      Method method, const Args&... args
    ) {
      BaseContract caller(
        "NativePathGuardCaller",
        Address(bytes::hex("0x00000000000000000000000000000000000000c0")),
        from, sdk.getOptions().getChainID()
      );
      Gas gas(1'000'000);
      PackedCallMessage<Method, const Args&...> message(
        from, to, gas, value, caller, method, args...
      );
      return messageInputEncoded(message);
    }

  }

  TEST_CASE("DEXV2 native routes reject short paths before indexing",
            "[integration][contract][dexv2][dexv2router][native-path-guard]") {
    const std::string exactNativeForTokens = "DEXV2Router02::swapExactNativeForTokens: INVALID_PATH";
    const std::string tokensForExactNative = "DEXV2Router02::swapTokensForExactNative: INVALID_PATH";
    const std::string exactTokensForNative = "DEXV2Router02::swapExactTokensForNative: INVALID_PATH";
    const std::string nativeForExactTokens = "DEXV2Router02::swapNativeForExactTokens: INVALID_PATH";

    SECTION("Empty and singleton paths are rejected through encoded and packed admission") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2NativePathGuardShort");
      NativePathGuardContext context = deployNativePathGuardContext(sdk);
      const std::vector<Address> empty;
      const std::vector<Address> singleton = {context.wrapped};
      const uint256_t amountOutMin(0);
      const uint256_t amountOut("1000000000000000");
      const uint256_t amountIn("1000000000000000000");
      const uint256_t amountInMax("10000000000000000000");
      const uint256_t nativeValue("10000000000000000000");

      requireNativePathGuardRejection(sdk, context, exactNativeForTokens, [&] {
        sdk.callFunction(
          context.router, nativeValue, &DEXV2Router02::swapExactNativeForTokens,
          amountOutMin, singleton, context.recipient, context.deadline
        );
      });
      requireNativePathGuardRejection(sdk, context, exactNativeForTokens, [&] {
        const Bytes input = nativePathGuardPackedInput(
          sdk, context.owner, context.router, nativeValue,
          &DEXV2Router02::swapExactNativeForTokens,
          amountOutMin, singleton, context.recipient, context.deadline
        );
        sdk.advanceChain({
          sdk.createNewTx(sdk.getChainOwnerAccount(), context.router, nativeValue, input)
        });
      });
      requireNativePathGuardRejection(sdk, context, exactNativeForTokens, [&] {
        sdk.callFunction(
          context.router, nativeValue, &DEXV2Router02::swapExactNativeForTokens,
          amountOutMin, empty, context.recipient, context.deadline
        );
      });
      requireNativePathGuardRejection(sdk, context, exactNativeForTokens, [&] {
        const Bytes input = nativePathGuardPackedInput(
          sdk, context.owner, context.router, nativeValue,
          &DEXV2Router02::swapExactNativeForTokens,
          amountOutMin, empty, context.recipient, context.deadline
        );
        sdk.advanceChain({
          sdk.createNewTx(sdk.getChainOwnerAccount(), context.router, nativeValue, input)
        });
      });

      requireNativePathGuardRejection(sdk, context, tokensForExactNative, [&] {
        sdk.callFunction(
          context.router, &DEXV2Router02::swapTokensForExactNative,
          amountOut, amountInMax, singleton, context.recipient, context.deadline
        );
      });
      requireNativePathGuardRejection(sdk, context, tokensForExactNative, [&] {
        const Bytes input = nativePathGuardPackedInput(
          sdk, context.owner, context.router, uint256_t(0),
          &DEXV2Router02::swapTokensForExactNative,
          amountOut, amountInMax, singleton, context.recipient, context.deadline
        );
        sdk.advanceChain({
          sdk.createNewTx(sdk.getChainOwnerAccount(), context.router, uint256_t(0), input)
        });
      });
      requireNativePathGuardRejection(sdk, context, tokensForExactNative, [&] {
        sdk.callFunction(
          context.router, &DEXV2Router02::swapTokensForExactNative,
          amountOut, amountInMax, empty, context.recipient, context.deadline
        );
      });
      requireNativePathGuardRejection(sdk, context, tokensForExactNative, [&] {
        const Bytes input = nativePathGuardPackedInput(
          sdk, context.owner, context.router, uint256_t(0),
          &DEXV2Router02::swapTokensForExactNative,
          amountOut, amountInMax, empty, context.recipient, context.deadline
        );
        sdk.advanceChain({
          sdk.createNewTx(sdk.getChainOwnerAccount(), context.router, uint256_t(0), input)
        });
      });

      requireNativePathGuardRejection(sdk, context, exactTokensForNative, [&] {
        sdk.callFunction(
          context.router, &DEXV2Router02::swapExactTokensForNative,
          amountIn, amountOutMin, singleton, context.recipient, context.deadline
        );
      });
      requireNativePathGuardRejection(sdk, context, exactTokensForNative, [&] {
        const Bytes input = nativePathGuardPackedInput(
          sdk, context.owner, context.router, uint256_t(0),
          &DEXV2Router02::swapExactTokensForNative,
          amountIn, amountOutMin, singleton, context.recipient, context.deadline
        );
        sdk.advanceChain({
          sdk.createNewTx(sdk.getChainOwnerAccount(), context.router, uint256_t(0), input)
        });
      });
      requireNativePathGuardRejection(sdk, context, exactTokensForNative, [&] {
        sdk.callFunction(
          context.router, &DEXV2Router02::swapExactTokensForNative,
          amountIn, amountOutMin, empty, context.recipient, context.deadline
        );
      });
      requireNativePathGuardRejection(sdk, context, exactTokensForNative, [&] {
        const Bytes input = nativePathGuardPackedInput(
          sdk, context.owner, context.router, uint256_t(0),
          &DEXV2Router02::swapExactTokensForNative,
          amountIn, amountOutMin, empty, context.recipient, context.deadline
        );
        sdk.advanceChain({
          sdk.createNewTx(sdk.getChainOwnerAccount(), context.router, uint256_t(0), input)
        });
      });

      requireNativePathGuardRejection(sdk, context, nativeForExactTokens, [&] {
        sdk.callFunction(
          context.router, nativeValue, &DEXV2Router02::swapNativeForExactTokens,
          amountOut, amountInMax, singleton, context.recipient, context.deadline
        );
      });
      requireNativePathGuardRejection(sdk, context, nativeForExactTokens, [&] {
        const Bytes input = nativePathGuardPackedInput(
          sdk, context.owner, context.router, nativeValue,
          &DEXV2Router02::swapNativeForExactTokens,
          amountOut, amountInMax, singleton, context.recipient, context.deadline
        );
        sdk.advanceChain({
          sdk.createNewTx(sdk.getChainOwnerAccount(), context.router, nativeValue, input)
        });
      });
      requireNativePathGuardRejection(sdk, context, nativeForExactTokens, [&] {
        sdk.callFunction(
          context.router, nativeValue, &DEXV2Router02::swapNativeForExactTokens,
          amountOut, amountInMax, empty, context.recipient, context.deadline
        );
      });
      requireNativePathGuardRejection(sdk, context, nativeForExactTokens, [&] {
        const Bytes input = nativePathGuardPackedInput(
          sdk, context.owner, context.router, nativeValue,
          &DEXV2Router02::swapNativeForExactTokens,
          amountOut, amountInMax, empty, context.recipient, context.deadline
        );
        sdk.advanceChain({
          sdk.createNewTx(sdk.getChainOwnerAccount(), context.router, nativeValue, input)
        });
      });
    }

    SECTION("Valid two-hop native paths still execute") {
      // deployNativePathGuardContext seeds both pairs with symmetric 1:1
      // reserves, so each two-hop quote is direction-independent. Every route
      // runs in its own fresh environment so one swap cannot shift the reserves
      // that the next route's oracle is computed from.
      const uint256_t seed("100000000000000000000");
      const uint256_t exactOut("1000000000000000");
      const uint256_t maxIn("10000000000000000000");
      const auto amountOutFor = [](
        const uint256_t& amountIn, const uint256_t& reserveIn, const uint256_t& reserveOut
      ) {
        const uint256_t amountInWithFee = amountIn * uint256_t(997);
        return (amountInWithFee * reserveOut)
          / (reserveIn * uint256_t(1000) + amountInWithFee);
      };

      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2NativePathGuardPositiveExactNative");
        NativePathGuardContext context = deployNativePathGuardContext(sdk);
        const std::vector<Address> path = {context.wrapped, context.tokenA, context.tokenB};
        const uint256_t amountIn("1000000000000000000");
        const uint256_t expected =
          amountOutFor(amountOutFor(amountIn, seed, seed), seed, seed);
        sdk.callFunction(
          context.router, amountIn, &DEXV2Router02::swapExactNativeForTokens,
          uint256_t(0), path, context.recipient, context.deadline
        );
        REQUIRE(
          sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.recipient)
            == expected
        );
      }

      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2NativePathGuardPositiveExactTokens");
        NativePathGuardContext context = deployNativePathGuardContext(sdk);
        const std::vector<Address> path = {context.tokenB, context.tokenA, context.wrapped};
        const uint256_t amountIn("1000000000000000000");
        const uint256_t expected =
          amountOutFor(amountOutFor(amountIn, seed, seed), seed, seed);
        const uint256_t recipientBefore = sdk.getNativeBalance(context.recipient);
        sdk.callFunction(
          context.router, &DEXV2Router02::swapExactTokensForNative,
          amountIn, uint256_t(0), path, context.recipient, context.deadline
        );
        REQUIRE(sdk.getNativeBalance(context.recipient) == recipientBefore + expected);
      }

      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2NativePathGuardPositiveTokensForExact");
        NativePathGuardContext context = deployNativePathGuardContext(sdk);
        const std::vector<Address> path = {context.tokenB, context.tokenA, context.wrapped};
        const uint256_t recipientBefore = sdk.getNativeBalance(context.recipient);
        sdk.callFunction(
          context.router, &DEXV2Router02::swapTokensForExactNative,
          exactOut, maxIn, path, context.recipient, context.deadline
        );
        REQUIRE(sdk.getNativeBalance(context.recipient) == recipientBefore + exactOut);
      }

      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testDEXV2NativePathGuardPositiveNativeForExact");
        NativePathGuardContext context = deployNativePathGuardContext(sdk);
        const std::vector<Address> path = {context.wrapped, context.tokenA, context.tokenB};
        sdk.callFunction(
          context.router, maxIn, &DEXV2Router02::swapNativeForExactTokens,
          exactOut, maxIn, path, context.recipient, context.deadline
        );
        REQUIRE(
          sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.recipient)
            == exactOut
        );
      }
    }
  }

  namespace {

    struct ReserveOrderContext {
      Address token0;
      Address token1;
      Address wrapped;
      Address factory;
      Address router;
      Address pair;
      Address owner;
      Address recipient;
      uint256_t deadline;
    };

    // Independent integer oracles: the same constant-product/fee formulas as
    // UniswapV2, written here so the test does not trust the library under test.
    uint256_t reserveOrderAmountOut(
      const uint256_t& amountIn, const uint256_t& reserveIn, const uint256_t& reserveOut
    ) {
      const uint256_t amountInWithFee = amountIn * uint256_t(997);
      return (amountInWithFee * reserveOut)
        / (reserveIn * uint256_t(1000) + amountInWithFee);
    }

    uint256_t reserveOrderAmountIn(
      const uint256_t& amountOut, const uint256_t& reserveIn, const uint256_t& reserveOut
    ) {
      return (reserveIn * amountOut * uint256_t(1000))
        / ((reserveOut - amountOut) * uint256_t(997)) + uint256_t(1);
    }

    ReserveOrderContext deployReserveOrderContext(
      SDKTestSuite& sdk, const uint256_t& reserve0, const uint256_t& reserve1
    ) {
      ReserveOrderContext context;
      Address tokenX = sdk.deployContract<ERC20>(
        std::string("ReserveOrderTokenX"), std::string("ROX"), uint8_t(18),
        uint256_t("1000000000000000000000000")
      );
      Address tokenY = sdk.deployContract<ERC20>(
        std::string("ReserveOrderTokenY"), std::string("ROY"), uint8_t(18),
        uint256_t("1000000000000000000000000")
      );
      context.wrapped = sdk.deployContract<NativeWrapper>(
        std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18)
      );
      context.factory = sdk.deployContract<DEXV2Factory>(Address());
      context.router = sdk.deployContract<DEXV2Router02>(context.factory, context.wrapped);
      context.owner = sdk.getChainOwnerAccount().address;
      context.recipient = Address(bytes::hex("0x00000000000000000000000000000000000000ab"));
      context.deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;

      sdk.callFunction(context.factory, &DEXV2Factory::createPair, tokenX, tokenY);
      context.pair = sdk.callViewFunction(
        context.factory, &DEXV2Factory::getPair, tokenX, tokenY
      );
      context.token0 = sdk.callViewFunction(context.pair, &DEXV2Pair::token0);
      context.token1 = sdk.callViewFunction(context.pair, &DEXV2Pair::token1);

      sdk.callFunction(
        context.token0, &ERC20::approve, context.router,
        uint256_t("1000000000000000000000000")
      );
      sdk.callFunction(
        context.token1, &ERC20::approve, context.router,
        uint256_t("1000000000000000000000000")
      );

      // Seed in the pair's canonical order. The pair is empty, so the
      // zero-reserve branch is taken and this seed is identical before/after
      // the fix; only the asymmetric reserves it leaves behind matter.
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.token0, context.token1, reserve0, reserve1,
        uint256_t(0), uint256_t(0), context.owner, context.deadline
      );
      return context;
    }

    void requireReserveOrderPair(
      SDKTestSuite& sdk, const ReserveOrderContext& context,
      const uint256_t& expectedReserve0, const uint256_t& expectedReserve1
    ) {
      std::tuple<uint256_t, uint256_t, uint256_t> reserves =
        sdk.callViewFunction(context.pair, &DEXV2Pair::getReserves);
      REQUIRE(std::get<0>(reserves) == expectedReserve0);
      REQUIRE(std::get<1>(reserves) == expectedReserve1);
      REQUIRE(
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.pair)
          == expectedReserve0
      );
      REQUIRE(
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.pair)
          == expectedReserve1
      );
    }

    template <typename Invoke>
    void requireReserveOrderRejection(const std::string& expected, Invoke&& invoke) {
      bool rejected = false;
      std::string rejection;
      try {
        invoke();
      } catch (const std::exception& e) {
        rejected = true;
        rejection = e.what();
      }
      CAPTURE(expected, rejection);
      REQUIRE(rejected);
      REQUIRE(rejection.find(expected) != std::string::npos);
    }

  }

  TEST_CASE("DEXV2 reserve order follows caller token order",
            "[integration][contract][dexv2][reserve-order]") {
    const uint256_t reserve0("10000");
    const uint256_t reserve1("20000");

    SECTION("Canonical-order exact input is unchanged") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testReserveOrderCanonicalExactIn");
      ReserveOrderContext context = deployReserveOrderContext(sdk, reserve0, reserve1);
      const uint256_t amountIn("1000");
      const uint256_t expectedOut = reserveOrderAmountOut(amountIn, reserve0, reserve1);
      REQUIRE(expectedOut == uint256_t("1813"));
      std::vector<Address> path = {context.token0, context.token1};
      sdk.callFunction(
        context.router, &DEXV2Router02::swapExactTokensForTokens,
        amountIn, expectedOut, path, context.recipient, context.deadline
      );
      REQUIRE(
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.recipient)
          == expectedOut
      );
      requireReserveOrderPair(
        sdk, context, reserve0 + amountIn, reserve1 - expectedOut
      );
    }

    SECTION("Reverse-order exact input uses caller token order") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testReserveOrderReverseExactIn");
      ReserveOrderContext context = deployReserveOrderContext(sdk, reserve0, reserve1);
      const uint256_t amountIn("1000");
      const uint256_t expectedOut = reserveOrderAmountOut(amountIn, reserve1, reserve0);
      REQUIRE(expectedOut == uint256_t("474"));
      const uint256_t ownerBefore =
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner);
      std::vector<Address> path = {context.token1, context.token0};
      sdk.callFunction(
        context.router, &DEXV2Router02::swapExactTokensForTokens,
        amountIn, expectedOut, path, context.recipient, context.deadline
      );
      REQUIRE(
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient)
          == expectedOut
      );
      REQUIRE(
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner)
          == ownerBefore - amountIn
      );
      requireReserveOrderPair(
        sdk, context, reserve0 - expectedOut, reserve1 + amountIn
      );
    }

    SECTION("Reverse-order exact output uses caller token order") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testReserveOrderReverseExactOut");
      ReserveOrderContext context = deployReserveOrderContext(sdk, reserve0, reserve1);
      const uint256_t amountOut("900");
      const uint256_t expectedIn = reserveOrderAmountIn(amountOut, reserve1, reserve0);
      REQUIRE(expectedIn == uint256_t("1984"));
      const uint256_t ownerBefore =
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner);
      std::vector<Address> path = {context.token1, context.token0};
      sdk.callFunction(
        context.router, &DEXV2Router02::swapTokensForExactTokens,
        amountOut, expectedIn, path, context.recipient, context.deadline
      );
      REQUIRE(
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient)
          == amountOut
      );
      REQUIRE(
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner)
          == ownerBefore - expectedIn
      );
      requireReserveOrderPair(
        sdk, context, reserve0 - amountOut, reserve1 + expectedIn
      );
    }

    SECTION("Reverse-order liquidity uses caller token order") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testReserveOrderReverseLiquidity");
      ReserveOrderContext context = deployReserveOrderContext(sdk, reserve0, reserve1);
      const uint256_t supplyBefore =
        sdk.callViewFunction(context.pair, &ERC20::totalSupply);
      const uint256_t ownerLpBefore =
        sdk.callViewFunction(context.pair, &ERC20::balanceOf, context.owner);
      const uint256_t ownerToken0Before =
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.owner);
      const uint256_t ownerToken1Before =
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner);
      const uint256_t expectedToken1("1000");
      const uint256_t expectedToken0("500");
      const uint256_t expectedLiquidity0 = expectedToken0 * supplyBefore / reserve0;
      const uint256_t expectedLiquidity1 = expectedToken1 * supplyBefore / reserve1;
      REQUIRE(expectedLiquidity0 == expectedLiquidity1);
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.token1, context.token0, expectedToken1, expectedToken1,
        uint256_t(0), uint256_t(0), context.owner, context.deadline
      );
      REQUIRE(
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.owner)
          == ownerToken0Before - expectedToken0
      );
      REQUIRE(
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner)
          == ownerToken1Before - expectedToken1
      );
      REQUIRE(
        sdk.callViewFunction(context.pair, &ERC20::balanceOf, context.owner)
          == ownerLpBefore + expectedLiquidity0
      );
      requireReserveOrderPair(
        sdk, context, reserve0 + expectedToken0, reserve1 + expectedToken1
      );
    }

    SECTION("Reverse-order liquidity respects the second branch") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testReserveOrderReverseLiquiditySecond");
      ReserveOrderContext context = deployReserveOrderContext(sdk, reserve0, reserve1);
      const uint256_t ownerToken0Before =
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.owner);
      const uint256_t ownerToken1Before =
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner);
      const uint256_t expectedToken1("200");
      const uint256_t expectedToken0("100");
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.token1, context.token0, uint256_t("1000"), expectedToken0,
        uint256_t(0), uint256_t(0), context.owner, context.deadline
      );
      REQUIRE(
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.owner)
          == ownerToken0Before - expectedToken0
      );
      REQUIRE(
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner)
          == ownerToken1Before - expectedToken1
      );
      requireReserveOrderPair(
        sdk, context, reserve0 + expectedToken0, reserve1 + expectedToken1
      );
    }

    SECTION("Reverse-order slippage rejection rolls back") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testReserveOrderReverseSlippage");
      ReserveOrderContext context = deployReserveOrderContext(sdk, reserve0, reserve1);
      const uint256_t ownerToken0Before =
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.owner);
      const uint256_t ownerToken1Before =
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner);
      // Correct mapping quotes 500 token0 for 1000 token1; 501 must reject.
      requireReserveOrderRejection("INSUFFICIENT_B_AMOUNT", [&] {
        sdk.callFunction(
          context.router, &DEXV2Router02::addLiquidity,
          context.token1, context.token0, uint256_t("1000"), uint256_t("1000"),
          uint256_t(0), uint256_t("501"), context.owner, context.deadline
        );
      });
      REQUIRE(
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.owner)
          == ownerToken0Before
      );
      REQUIRE(
        sdk.callViewFunction(context.token1, &ERC20::balanceOf, context.owner)
          == ownerToken1Before
      );
      requireReserveOrderPair(sdk, context, reserve0, reserve1);
    }

    SECTION("Equal reserves mask the ordering defect") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testReserveOrderEqualReserves");
      const uint256_t equal("10000");
      ReserveOrderContext context = deployReserveOrderContext(sdk, equal, equal);
      const uint256_t amountIn("1000");
      const uint256_t expectedOut = reserveOrderAmountOut(amountIn, equal, equal);
      REQUIRE(expectedOut == uint256_t("906"));
      std::vector<Address> path = {context.token1, context.token0};
      sdk.callFunction(
        context.router, &DEXV2Router02::swapExactTokensForTokens,
        amountIn, expectedOut, path, context.recipient, context.deadline
      );
      REQUIRE(
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient)
          == expectedOut
      );
      requireReserveOrderPair(sdk, context, equal - expectedOut, equal + amountIn);
    }

    SECTION("Reverse-order quote survives snapshot and reload") {
      ReserveOrderContext context;
      std::unique_ptr<Options> options;
      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testReserveOrderSnapshot");
        context = deployReserveOrderContext(sdk, reserve0, reserve1);
        options = std::make_unique<Options>(sdk.getOptions());
        sdk.saveSnapshot();
      }
      SDKTestSuite sdk(*options);
      REQUIRE(sdk.callViewFunction(context.pair, &DEXV2Pair::token0) == context.token0);
      REQUIRE(sdk.callViewFunction(context.pair, &DEXV2Pair::token1) == context.token1);
      requireReserveOrderPair(sdk, context, reserve0, reserve1);
      context.deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;
      const uint256_t amountIn("1000");
      const uint256_t expectedOut = reserveOrderAmountOut(amountIn, reserve1, reserve0);
      std::vector<Address> path = {context.token1, context.token0};
      sdk.callFunction(
        context.router, &DEXV2Router02::swapExactTokensForTokens,
        amountIn, expectedOut, path, context.recipient, context.deadline
      );
      REQUIRE(
        sdk.callViewFunction(context.token0, &ERC20::balanceOf, context.recipient)
          == expectedOut
      );
      requireReserveOrderPair(
        sdk, context, reserve0 - expectedOut, reserve1 + amountIn
      );
    }
  }

  namespace {

    struct LiquidityMinContext {
      Address tokenA;
      Address tokenB;
      Address factory;
      Address router;
      Address owner;
      uint256_t deadline;
    };

    LiquidityMinContext deployLiquidityMinContext(SDKTestSuite& sdk, bool withPair) {
      LiquidityMinContext context;
      context.tokenA = sdk.deployContract<ERC20>(
        std::string("LiquidityMinTokenA"), std::string("LMA"), uint8_t(18),
        uint256_t("1000000000000000000000000")
      );
      context.tokenB = sdk.deployContract<ERC20>(
        std::string("LiquidityMinTokenB"), std::string("LMB"), uint8_t(18),
        uint256_t("1000000000000000000000000")
      );
      Address wrapped = sdk.deployContract<NativeWrapper>(
        std::string("WSPARQ"), std::string("WSPARQ"), uint8_t(18)
      );
      context.factory = sdk.deployContract<DEXV2Factory>(Address());
      context.router = sdk.deployContract<DEXV2Router02>(context.factory, wrapped);
      context.owner = sdk.getChainOwnerAccount().address;
      context.deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;
      sdk.callFunction(
        context.tokenA, &ERC20::approve, context.router,
        uint256_t("1000000000000000000000000")
      );
      sdk.callFunction(
        context.tokenB, &ERC20::approve, context.router,
        uint256_t("1000000000000000000000000")
      );
      if (withPair) {
        sdk.callFunction(
          context.factory, &DEXV2Factory::createPair, context.tokenA, context.tokenB
        );
      }
      return context;
    }

    struct LiquidityMinTokenSnapshot {
      uint256_t ownerTokenA;
      uint256_t ownerTokenB;
      std::size_t tokenAEvents;
      std::size_t tokenBEvents;
    };

    LiquidityMinTokenSnapshot snapshotLiquidityMinTokens(
      SDKTestSuite& sdk, const LiquidityMinContext& context
    ) {
      LiquidityMinTokenSnapshot snapshot;
      snapshot.ownerTokenA = sdk.callViewFunction(
        context.tokenA, &ERC20::balanceOf, context.owner
      );
      snapshot.ownerTokenB = sdk.callViewFunction(
        context.tokenB, &ERC20::balanceOf, context.owner
      );
      snapshot.tokenAEvents = sdk.getEventsEmittedByAddress<ERC20>(
        context.tokenA, &ERC20::Transfer
      ).size();
      snapshot.tokenBEvents = sdk.getEventsEmittedByAddress<ERC20>(
        context.tokenB, &ERC20::Transfer
      ).size();
      return snapshot;
    }

    void requireLiquidityMinTokens(
      SDKTestSuite& sdk, const LiquidityMinContext& context,
      const LiquidityMinTokenSnapshot& expected
    ) {
      REQUIRE(
        sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.owner)
          == expected.ownerTokenA
      );
      REQUIRE(
        sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.owner)
          == expected.ownerTokenB
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenA, &ERC20::Transfer).size()
          == expected.tokenAEvents
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenB, &ERC20::Transfer).size()
          == expected.tokenBEvents
      );
    }

    struct LiquidityMinPairSnapshot {
      uint256_t ownerTokenA;
      uint256_t ownerTokenB;
      uint256_t pairTokenA;
      uint256_t pairTokenB;
      uint256_t reserve0;
      uint256_t reserve1;
      uint256_t totalSupply;
      uint256_t ownerLp;
      std::size_t tokenAEvents;
      std::size_t tokenBEvents;
      std::size_t pairEvents;
    };

    LiquidityMinPairSnapshot snapshotLiquidityMinPair(
      SDKTestSuite& sdk, const LiquidityMinContext& context, const Address& pair
    ) {
      LiquidityMinPairSnapshot snapshot;
      snapshot.ownerTokenA = sdk.callViewFunction(
        context.tokenA, &ERC20::balanceOf, context.owner
      );
      snapshot.ownerTokenB = sdk.callViewFunction(
        context.tokenB, &ERC20::balanceOf, context.owner
      );
      snapshot.pairTokenA = sdk.callViewFunction(
        context.tokenA, &ERC20::balanceOf, pair
      );
      snapshot.pairTokenB = sdk.callViewFunction(
        context.tokenB, &ERC20::balanceOf, pair
      );
      std::tuple<uint256_t, uint256_t, uint256_t> reserves =
        sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
      snapshot.reserve0 = std::get<0>(reserves);
      snapshot.reserve1 = std::get<1>(reserves);
      snapshot.totalSupply = sdk.callViewFunction(pair, &ERC20::totalSupply);
      snapshot.ownerLp = sdk.callViewFunction(pair, &ERC20::balanceOf, context.owner);
      snapshot.tokenAEvents = sdk.getEventsEmittedByAddress<ERC20>(
        context.tokenA, &ERC20::Transfer
      ).size();
      snapshot.tokenBEvents = sdk.getEventsEmittedByAddress<ERC20>(
        context.tokenB, &ERC20::Transfer
      ).size();
      snapshot.pairEvents = sdk.getEventsEmittedByAddress<ERC20>(
        pair, &ERC20::Transfer
      ).size();
      return snapshot;
    }

    void requireLiquidityMinPair(
      SDKTestSuite& sdk, const LiquidityMinContext& context, const Address& pair,
      const LiquidityMinPairSnapshot& expected
    ) {
      REQUIRE(
        sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.owner)
          == expected.ownerTokenA
      );
      REQUIRE(
        sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.owner)
          == expected.ownerTokenB
      );
      REQUIRE(
        sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, pair)
          == expected.pairTokenA
      );
      REQUIRE(
        sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, pair)
          == expected.pairTokenB
      );
      std::tuple<uint256_t, uint256_t, uint256_t> reserves =
        sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
      REQUIRE(std::get<0>(reserves) == expected.reserve0);
      REQUIRE(std::get<1>(reserves) == expected.reserve1);
      REQUIRE(sdk.callViewFunction(pair, &ERC20::totalSupply) == expected.totalSupply);
      REQUIRE(
        sdk.callViewFunction(pair, &ERC20::balanceOf, context.owner) == expected.ownerLp
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenA, &ERC20::Transfer).size()
          == expected.tokenAEvents
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenB, &ERC20::Transfer).size()
          == expected.tokenBEvents
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(pair, &ERC20::Transfer).size()
          == expected.pairEvents
      );
    }

    template <typename Invoke>
    void requireLiquidityMinRejection(const std::string& expected, Invoke&& invoke) {
      bool rejected = false;
      std::string rejection;
      try {
        invoke();
      } catch (const std::exception& e) {
        rejected = true;
        rejection = e.what();
      }
      CAPTURE(expected, rejection);
      REQUIRE(rejected);
      REQUIRE(rejection.find(expected) != std::string::npos);
    }

    // Assert that an accepted add of `selected` on each side moved owner and
    // pair state by exactly the minted liquidity, starting from `before`.
    void requireLiquidityMinSettled(
      SDKTestSuite& sdk, const LiquidityMinContext& context, const Address& pair,
      const LiquidityMinPairSnapshot& before, const uint256_t& selected
    ) {
      const uint256_t expectedLiquidity =
        selected * before.totalSupply / before.reserve0;
      REQUIRE(expectedLiquidity == selected);
      REQUIRE(
        sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.owner)
          == before.ownerTokenA - selected
      );
      REQUIRE(
        sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.owner)
          == before.ownerTokenB - selected
      );
      REQUIRE(
        sdk.callViewFunction(pair, &ERC20::totalSupply)
          == before.totalSupply + expectedLiquidity
      );
      REQUIRE(
        sdk.callViewFunction(pair, &ERC20::balanceOf, context.owner)
          == before.ownerLp + expectedLiquidity
      );
      std::tuple<uint256_t, uint256_t, uint256_t> reserves =
        sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
      REQUIRE(std::get<0>(reserves) == before.reserve0 + selected);
      REQUIRE(std::get<1>(reserves) == before.reserve1 + selected);
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenA, &ERC20::Transfer).size()
          == before.tokenAEvents + 1
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenB, &ERC20::Transfer).size()
          == before.tokenBEvents + 1
      );
    }

    // Populated pair: seed equal reserves, then reject a minimum one unit above
    // the selected amount, and replay at the exact selected amount and one unit
    // below it; both accepted replays must settle the same selected amounts.
    void runPopulatedLiquidityMinSection(
      SDKTestSuite& sdk, const LiquidityMinContext& context,
      const uint256_t& amountADesired, const uint256_t& amountBDesired,
      const uint256_t& amountAMin, const uint256_t& amountBMin,
      const uint256_t& relaxedAMin, const uint256_t& relaxedBMin,
      const std::string& expected
    ) {
      const uint256_t seed("10000");
      const uint256_t selected("1000");
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.tokenA, context.tokenB, seed, seed, uint256_t(0), uint256_t(0),
        context.owner, context.deadline
      );
      const Address pair = sdk.callViewFunction(
        context.factory, &DEXV2Factory::getPair, context.tokenA, context.tokenB
      );
      REQUIRE(pair != Address());
      const LiquidityMinPairSnapshot before = snapshotLiquidityMinPair(sdk, context, pair);
      REQUIRE(before.totalSupply == seed);
      REQUIRE(before.ownerLp == seed - uint256_t(1000));

      requireLiquidityMinRejection(expected, [&] {
        sdk.callFunction(
          context.router, &DEXV2Router02::addLiquidity,
          context.tokenA, context.tokenB, amountADesired, amountBDesired,
          amountAMin, amountBMin, context.owner, context.deadline
        );
      });
      requireLiquidityMinPair(sdk, context, pair, before);

      // Minimum equal to the selected amount must accept.
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.tokenA, context.tokenB, amountADesired, amountBDesired,
        relaxedAMin, relaxedBMin, context.owner, context.deadline
      );
      requireLiquidityMinSettled(sdk, context, pair, before, selected);

      // Minimum one unit below the selected amount must also accept.
      const LiquidityMinPairSnapshot afterEqual =
        snapshotLiquidityMinPair(sdk, context, pair);
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.tokenA, context.tokenB, amountADesired, amountBDesired,
        selected - uint256_t(1), selected - uint256_t(1),
        context.owner, context.deadline
      );
      requireLiquidityMinSettled(sdk, context, pair, afterEqual, selected);
    }

    // Pair absent: an accepted first-liquidity minimum must create exactly one
    // pair and settle the full desired amounts, locking 1000 LP at zero.
    void runFirstLiquidityAcceptance(
      SDKTestSuite& sdk, const LiquidityMinContext& context,
      const uint256_t& acceptAMin, const uint256_t& acceptBMin
    ) {
      const uint256_t seed("10000");
      const LiquidityMinTokenSnapshot before = snapshotLiquidityMinTokens(sdk, context);
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.tokenA, context.tokenB, seed, seed, acceptAMin, acceptBMin,
        context.owner, context.deadline
      );
      const Address pair = sdk.callViewFunction(
        context.factory, &DEXV2Factory::getPair, context.tokenA, context.tokenB
      );
      REQUIRE(pair != Address());
      REQUIRE(
        sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.owner)
          == before.ownerTokenA - seed
      );
      REQUIRE(
        sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.owner)
          == before.ownerTokenB - seed
      );
      std::tuple<uint256_t, uint256_t, uint256_t> reserves =
        sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
      REQUIRE(std::get<0>(reserves) == seed);
      REQUIRE(std::get<1>(reserves) == seed);
      REQUIRE(sdk.callViewFunction(pair, &ERC20::totalSupply) == seed);
      REQUIRE(
        sdk.callViewFunction(pair, &ERC20::balanceOf, context.owner)
          == seed - uint256_t(1000)
      );
      REQUIRE(
        sdk.callViewFunction(
          pair, &ERC20::balanceOf,
          Address(Hex::toBytes("0x0000000000000000000000000000000000000000"))
        ) == uint256_t(1000)
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenA, &ERC20::Transfer).size()
          == before.tokenAEvents + 1
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenB, &ERC20::Transfer).size()
          == before.tokenBEvents + 1
      );
    }

    // Pair absent: a first-liquidity minimum one unit above the desired amount
    // must reject before pair/token/LP effects commit; the equal minimum must
    // create exactly one pair and settle.
    void runFirstLiquidityMinSection(
      SDKTestSuite& sdk, const LiquidityMinContext& context,
      const uint256_t& amountAMin, const uint256_t& amountBMin,
      const std::string& expected
    ) {
      const uint256_t seed("10000");
      const LiquidityMinTokenSnapshot before = snapshotLiquidityMinTokens(sdk, context);
      requireLiquidityMinRejection(expected, [&] {
        sdk.callFunction(
          context.router, &DEXV2Router02::addLiquidity,
          context.tokenA, context.tokenB, seed, seed, amountAMin, amountBMin,
          context.owner, context.deadline
        );
      });
      REQUIRE(
        sdk.callViewFunction(
          context.factory, &DEXV2Factory::getPair, context.tokenA, context.tokenB
        ) == Address()
      );
      requireLiquidityMinTokens(sdk, context, before);

      runFirstLiquidityAcceptance(sdk, context, seed, seed);
    }

    // Pair exists but has never been seeded (factory-created, reserves 0/0):
    // the reserveA==0 && reserveB==0 first-liquidity branch must enforce both
    // literal minima before any token/LP effect, then accept equal and
    // one-below minima and settle exactly.
    void runZeroReserveLiquidityMinSection(
      SDKTestSuite& sdk, const LiquidityMinContext& context,
      const uint256_t& amountAMin, const uint256_t& amountBMin,
      const std::string& expected
    ) {
      const uint256_t seed("10000");
      const Address pair = sdk.callViewFunction(
        context.factory, &DEXV2Factory::getPair, context.tokenA, context.tokenB
      );
      REQUIRE(pair != Address());
      const LiquidityMinPairSnapshot before =
        snapshotLiquidityMinPair(sdk, context, pair);
      REQUIRE(before.reserve0 == 0);
      REQUIRE(before.reserve1 == 0);
      REQUIRE(before.totalSupply == 0);
      REQUIRE(before.ownerLp == 0);

      requireLiquidityMinRejection(expected, [&] {
        sdk.callFunction(
          context.router, &DEXV2Router02::addLiquidity,
          context.tokenA, context.tokenB, seed, seed, amountAMin, amountBMin,
          context.owner, context.deadline
        );
      });
      // The factory pair must still exist with untouched reserves/supply.
      REQUIRE(
        sdk.callViewFunction(
          context.factory, &DEXV2Factory::getPair, context.tokenA, context.tokenB
        ) == pair
      );
      requireLiquidityMinPair(sdk, context, pair, before);
      REQUIRE(
        sdk.callViewFunction(
          pair, &ERC20::balanceOf,
          Address(Hex::toBytes("0x0000000000000000000000000000000000000000"))
        ) == 0
      );

      // Minimum equal to the selected first-liquidity amount must accept.
      const LiquidityMinPairSnapshot afterRejection =
        snapshotLiquidityMinPair(sdk, context, pair);
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.tokenA, context.tokenB, seed, seed, seed, seed,
        context.owner, context.deadline
      );
      REQUIRE(
        sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.owner)
          == afterRejection.ownerTokenA - seed
      );
      REQUIRE(
        sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.owner)
          == afterRejection.ownerTokenB - seed
      );
      std::tuple<uint256_t, uint256_t, uint256_t> reserves =
        sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
      REQUIRE(std::get<0>(reserves) == seed);
      REQUIRE(std::get<1>(reserves) == seed);
      REQUIRE(sdk.callViewFunction(pair, &ERC20::totalSupply) == seed);
      REQUIRE(
        sdk.callViewFunction(pair, &ERC20::balanceOf, context.owner)
          == seed - uint256_t(1000)
      );
      REQUIRE(
        sdk.callViewFunction(
          pair, &ERC20::balanceOf,
          Address(Hex::toBytes("0x0000000000000000000000000000000000000000"))
        ) == uint256_t(1000)
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenA, &ERC20::Transfer).size()
          == afterRejection.tokenAEvents + 1
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenB, &ERC20::Transfer).size()
          == afterRejection.tokenBEvents + 1
      );

      // Minimum one unit below the selected amount must also accept; the pair
      // is now populated so the standard branch settles the same amounts.
      const LiquidityMinPairSnapshot afterEqual =
        snapshotLiquidityMinPair(sdk, context, pair);
      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.tokenA, context.tokenB, seed, seed,
        seed - uint256_t(1), seed - uint256_t(1),
        context.owner, context.deadline
      );
      requireLiquidityMinSettled(sdk, context, pair, afterEqual, seed);
    }

    // First-mint boundary characterization: a factory-created pair with zero
    // reserves is funded through the router at exact sqrt(a0*a1) boundaries.
    void requireFirstMintRejected(
      SDKTestSuite& sdk, const LiquidityMinContext& context,
      const uint256_t& seedA, const uint256_t& seedB,
      const std::string& expected
    ) {
      const Address pair = sdk.callViewFunction(
        context.factory, &DEXV2Factory::getPair, context.tokenA, context.tokenB
      );
      REQUIRE(pair != Address());
      const LiquidityMinPairSnapshot before =
        snapshotLiquidityMinPair(sdk, context, pair);
      REQUIRE(before.reserve0 == 0);
      REQUIRE(before.reserve1 == 0);
      REQUIRE(before.totalSupply == 0);

      if (expected.empty()) {
        // 999x999: sqrt(999*999) < MINIMUM_LIQUIDITY, so the checked uint256
        // subtraction in DEXV2Pair::mint underflows instead of returning zero.
        // The rejection must still roll the whole add back with no effects.
        bool rejected = false;
        try {
          sdk.callFunction(
            context.router, &DEXV2Router02::addLiquidity,
            context.tokenA, context.tokenB, seedA, seedB,
            uint256_t(0), uint256_t(0), context.owner, context.deadline
          );
        } catch (const std::exception&) {
          rejected = true;
        }
        REQUIRE(rejected);
      } else {
        requireLiquidityMinRejection(expected, [&] {
          sdk.callFunction(
            context.router, &DEXV2Router02::addLiquidity,
            context.tokenA, context.tokenB, seedA, seedB,
            uint256_t(0), uint256_t(0), context.owner, context.deadline
          );
        });
      }

      requireLiquidityMinPair(sdk, context, pair, before);
      REQUIRE(
        sdk.callViewFunction(
          pair, &ERC20::balanceOf,
          Address(Hex::toBytes("0x0000000000000000000000000000000000000000"))
        ) == 0
      );
    }

    void requireFirstMintAccepted(
      SDKTestSuite& sdk, const LiquidityMinContext& context,
      const uint256_t& seedA, const uint256_t& seedB,
      const uint256_t& expectedLiquidity
    ) {
      const Address pair = sdk.callViewFunction(
        context.factory, &DEXV2Factory::getPair, context.tokenA, context.tokenB
      );
      REQUIRE(pair != Address());
      const LiquidityMinPairSnapshot before =
        snapshotLiquidityMinPair(sdk, context, pair);
      REQUIRE(before.reserve0 == 0);
      REQUIRE(before.reserve1 == 0);
      REQUIRE(before.totalSupply == 0);

      sdk.callFunction(
        context.router, &DEXV2Router02::addLiquidity,
        context.tokenA, context.tokenB, seedA, seedB,
        uint256_t(0), uint256_t(0), context.owner, context.deadline
      );

      REQUIRE(
        sdk.callViewFunction(context.tokenA, &ERC20::balanceOf, context.owner)
          == before.ownerTokenA - seedA
      );
      REQUIRE(
        sdk.callViewFunction(context.tokenB, &ERC20::balanceOf, context.owner)
          == before.ownerTokenB - seedB
      );
      const Address token0 = sdk.callViewFunction(pair, &DEXV2Pair::token0);
      const uint256_t expectedReserve0 =
        context.tokenA == token0 ? seedA : seedB;
      const uint256_t expectedReserve1 =
        context.tokenA == token0 ? seedB : seedA;
      std::tuple<uint256_t, uint256_t, uint256_t> reserves =
        sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
      REQUIRE(std::get<0>(reserves) == expectedReserve0);
      REQUIRE(std::get<1>(reserves) == expectedReserve1);
      REQUIRE(
        sdk.callViewFunction(pair, &ERC20::totalSupply)
          == uint256_t(1000) + expectedLiquidity
      );
      REQUIRE(
        sdk.callViewFunction(pair, &ERC20::balanceOf, context.owner)
          == expectedLiquidity
      );
      REQUIRE(
        sdk.callViewFunction(
          pair, &ERC20::balanceOf,
          Address(Hex::toBytes("0x0000000000000000000000000000000000000000"))
        ) == uint256_t(1000)
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenA, &ERC20::Transfer).size()
          == before.tokenAEvents + 1
      );
      REQUIRE(
        sdk.getEventsEmittedByAddress<ERC20>(context.tokenB, &ERC20::Transfer).size()
          == before.tokenBEvents + 1
      );
    }

  }

  TEST_CASE("DEXV2 liquidity minima matrix",
            "[integration][contract][dexv2][liquidity-min-matrix]") {
    const uint256_t one("1");

    SECTION("Populated B-optimized branch rejects token-B minimum above selected") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinPopulatedB");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      runPopulatedLiquidityMinSection(
        sdk, context, uint256_t(1000), uint256_t(2000),
        uint256_t(0), uint256_t(1000) + one,
        uint256_t(0), uint256_t(1000), "INSUFFICIENT_B_AMOUNT"
      );
    }

    SECTION("Populated B-optimized branch rejects token-A minimum above selected") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinPopulatedBA");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      runPopulatedLiquidityMinSection(
        sdk, context, uint256_t(1000), uint256_t(2000),
        uint256_t(1000) + one, uint256_t(0),
        uint256_t(1000), uint256_t(0), "INSUFFICIENT_A_AMOUNT"
      );
    }

    SECTION("Populated A-optimized branch rejects token-A minimum above selected") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinPopulatedA");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      runPopulatedLiquidityMinSection(
        sdk, context, uint256_t(2000), uint256_t(1000),
        uint256_t(1000) + one, uint256_t(0),
        uint256_t(1000), uint256_t(0), "INSUFFICIENT_A_AMOUNT"
      );
    }

    SECTION("Populated A-optimized branch rejects token-B minimum above selected") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinPopulatedAB");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      runPopulatedLiquidityMinSection(
        sdk, context, uint256_t(2000), uint256_t(1000),
        uint256_t(0), uint256_t(1000) + one,
        uint256_t(0), uint256_t(1000), "INSUFFICIENT_B_AMOUNT"
      );
    }

    SECTION("Pair-absent first liquidity rejects token-A minimum") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinFirstA");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, false);
      runFirstLiquidityMinSection(
        sdk, context, uint256_t(10000) + one, uint256_t(0),
        "INSUFFICIENT_A_AMOUNT"
      );
    }

    SECTION("Pair-absent first liquidity rejects token-B minimum") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinFirstB");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, false);
      runFirstLiquidityMinSection(
        sdk, context, uint256_t(0), uint256_t(10000) + one,
        "INSUFFICIENT_B_AMOUNT"
      );
    }

    SECTION("Pair-absent first liquidity accepts token-A minimum one unit below desired") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinFirstABelow");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, false);
      runFirstLiquidityAcceptance(
        sdk, context, uint256_t(10000) - one, uint256_t(0)
      );
    }

    SECTION("Pair-absent first liquidity accepts token-B minimum one unit below desired") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinFirstBBelow");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, false);
      runFirstLiquidityAcceptance(
        sdk, context, uint256_t(0), uint256_t(10000) - one
      );
    }

    SECTION("Zero-reserve first liquidity rejects token-A minimum") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinZeroReserveA");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      runZeroReserveLiquidityMinSection(
        sdk, context, uint256_t(10000) + one, uint256_t(0),
        "INSUFFICIENT_A_AMOUNT"
      );
    }

    SECTION("Zero-reserve first liquidity rejects token-B minimum") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinZeroReserveB");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      runZeroReserveLiquidityMinSection(
        sdk, context, uint256_t(0), uint256_t(10000) + one,
        "INSUFFICIENT_B_AMOUNT"
      );
    }

    SECTION("First mint 999x999 underflow rejects without effects") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinMint999");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      requireFirstMintRejected(
        sdk, context, uint256_t(999), uint256_t(999), std::string()
      );
    }

    SECTION("First mint 1000x1000 rejects because floor liquidity equals minimum") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinMint1000");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      requireFirstMintRejected(
        sdk, context, uint256_t(1000), uint256_t(1000),
        "INSUFFICIENT_LIQUIDITY_MINTED"
      );
    }

    SECTION("First mint 1001x1000 rejects because floor liquidity equals minimum") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinMint1001x1000");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      requireFirstMintRejected(
        sdk, context, uint256_t(1001), uint256_t(1000),
        "INSUFFICIENT_LIQUIDITY_MINTED"
      );
    }

    SECTION("First mint 1001x1001 accepts and locks the minimum") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment("testLiquidityMinMint1001");
      LiquidityMinContext context = deployLiquidityMinContext(sdk, true);
      requireFirstMintAccepted(
        sdk, context, uint256_t(1001), uint256_t(1001), uint256_t(1)
      );
    }
  }

  // ---------------------------------------------------------------------------
  // Checked token settlement.
  //
  // The fixtures below deploy a token that answers balanceOf() with a constant
  // 2000 and answers transfer()/transferFrom() with canonical true while moving
  // nothing. It is a deterministic one-sided/failed settlement leg: a consumer
  // that only decodes the boolean result accepts it, while a consumer that
  // measures the actual debit and credit rejects it. Every rejection is asserted
  // by reason (SHORT_TRANSFER) so a downstream incidental failure such as the
  // pair K check or INSUFFICIENT_LIQUIDITY_MINTED cannot be mistaken for proof
  // of checked settlement. Assertions are non-fatal CHECKs so a defective build
  // reports every failed invariant instead of stopping at the first one.
  // ---------------------------------------------------------------------------
  namespace {
    Bytes checkedSettlementInitCode(const Bytes& runtime) {
      const uint8_t n = static_cast<uint8_t>(runtime.size());
      Bytes code{0x60, n, 0x60, 0x0c, 0x60, 0x00, 0x39, 0x60, n, 0x60, 0x00, 0xf3};
      code.insert(code.end(), runtime.begin(), runtime.end());
      return code;
    }

    // balanceOf (calldata size 36) -> 2000; every other selector -> true (1).
    Bytes checkedSettlementNoOpRuntime() {
      return Bytes{
        0x36, 0x60, 0x24, 0x14, 0x60, 0x11, 0x57,
        0x60, 0x01, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3,
        0x5b,
        0x61, 0x07, 0xd0, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3
      };
    }

    Address deployCheckedSettlementNoOpToken(SDKTestSuite& sdk) {
      return sdk.deployBytecode(
        checkedSettlementInitCode(checkedSettlementNoOpRuntime())
      );
    }

    // Same constant balanceOf, but transfer()/transferFrom() re-enters the
    // caller with the getReserves() view selector before returning canonical
    // true. The reentrant view call succeeds, yet the token moves nothing; a
    // consumer that only reads the boolean result still cannot notice that no
    // value settled, so only the debit/credit measurement can reject it.
    Address deployCheckedSettlementReentrantToken(SDKTestSuite& sdk) {
      return sdk.deployBytecode(Hex::toBytes(
        "0x6036600c60003960366000f3"
        "36602414602a57630902f1ac60e01b60005260006000600460006000335af1"
        "50600160005260206000f35b6107d060005260206000f3"
      ));
    }

    // Same constant balanceOf and canonical true return, but the callback is a
    // *state-changing* pair entry point (`sync()` selector 0xfff6cae9) rather
    // than the read-only getReserves() view. The pair's reentrancy guard rejects
    // the nested sync while the outer burn still holds the lock; the token
    // ignores the failed call and reports success without moving value, so only
    // the measured settlement delta can reject the leg.
    Address deployCheckedSettlementReentrantSyncToken(SDKTestSuite& sdk) {
      return sdk.deployBytecode(Hex::toBytes(
        "0x6036600c60003960366000f3"
        "36602414602a5763fff6cae960e01b60005260006000600460006000335af1"
        "50600160005260206000f35b6107d060005260206000f3"
      ));
    }

    uint256_t checkedSettlementDeadline() {
      return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()
      ).count() + 60000000;
    }

    Address checkedSettlementRecipient() {
      return Address(bytes::hex("0x00000000000000000000000000000000000000aa"));
    }

    template <typename Fn>
    void requireCheckedSettlementRejection(Fn action, const std::string& expected) {
      bool rejected = false;
      std::string message;
      try {
        action();
      } catch (const std::exception& error) {
        rejected = true;
        message = error.what();
      }
      CAPTURE(message);
      CHECK(rejected);
      CHECK(message.find(expected) != std::string::npos);
    }

    struct CheckedSettlementMockPair {
      Address mock;
      Address other;
      Address factory;
      Address pair;
      Address router;
    };

    // Builds a pair between the no-op token and a real ERC20 (or the native
    // wrapper), seeds the real side so the pair has live reserves, then syncs.
    // `donation` adds real-side excess so the baseline pair K check is satisfied
    // even when the mock-side input leg moves nothing.
    CheckedSettlementMockPair deployCheckedSettlementMockPair(
      SDKTestSuite& sdk, bool otherIsWrapped,
      const uint256_t& otherSeed, const uint256_t& donation
    ) {
      CheckedSettlementMockPair context;
      context.mock = deployCheckedSettlementNoOpToken(sdk);
      if (otherIsWrapped) {
        context.other = sdk.deployContract<NativeWrapper>(
          std::string("CheckedSettlementWrapped"), std::string("CSW"), uint8_t(18)
        );
      } else {
        context.other = sdk.deployContract<ERC20>(
          std::string("CheckedSettlementReal"), std::string("CSR"), uint8_t(18),
          uint256_t("1000000")
        );
      }
      context.factory = sdk.deployContract<DEXV2Factory>(Address());
      context.router = sdk.deployContract<DEXV2Router02>(
        context.factory, otherIsWrapped ? context.other : Address()
      );
      sdk.callFunction(context.factory, &DEXV2Factory::createPair, context.mock, context.other);
      context.pair = sdk.callViewFunction(
        context.factory, &DEXV2Factory::getPair, context.mock, context.other
      );
      if (otherIsWrapped) {
        // deposit() takes no arguments, so the trailing uint256_t is the call
        // value, not an encoded argument (value + zero-arg function overload).
        // Fund the seed and the later donation so the donation transfer cannot
        // underflow the wrapper owner balance during fixture setup.
        sdk.callFunction(context.other, &NativeWrapper::deposit, otherSeed + donation);
      }
      if (otherSeed > uint256_t(0)) {
        sdk.callFunction(context.other, &ERC20::transfer, context.pair, otherSeed);
      }
      sdk.callFunction(context.pair, &DEXV2Pair::sync);
      if (donation > uint256_t(0)) {
        sdk.callFunction(context.other, &ERC20::transfer, context.pair, donation);
      }
      return context;
    }

    void checkCheckedSettlementReserves(
      SDKTestSuite& sdk, const Address& pair,
      const uint256_t& expected0, const uint256_t& expected1
    ) {
      auto reserves = sdk.callViewFunction(pair, &DEXV2Pair::getReserves);
      CHECK(std::get<0>(reserves) == expected0);
      CHECK(std::get<1>(reserves) == expected1);
    }

    struct CheckedSettlementNativeFixture {
      Address token;
      Address wrapped;
      Address factory;
      Address router;
      Address pair;
      Address owner;
      uint256_t deadline;
    };

    // Deploys a token/native pair through the router and seeds both sides with
    // `seed`, so the pair holds `seed`/`seed` and the owner holds `seed - 1000`
    // LP (the 1000 minimum is permanently locked).
    CheckedSettlementNativeFixture deployCheckedSettlementNativeFixture(
      SDKTestSuite& sdk, const std::string& prefix, const uint256_t& seed
    ) {
      CheckedSettlementNativeFixture fixture;
      fixture.token = sdk.deployContract<ERC20>(
        prefix + "Token", prefix + "TK", uint8_t(18), uint256_t("1000000")
      );
      fixture.wrapped = sdk.deployContract<NativeWrapper>(
        prefix + "Wrapped", prefix + "WR", uint8_t(18)
      );
      fixture.factory = sdk.deployContract<DEXV2Factory>(Address());
      fixture.router = sdk.deployContract<DEXV2Router02>(fixture.factory, fixture.wrapped);
      fixture.owner = sdk.getChainOwnerAccount().address;
      fixture.deadline = checkedSettlementDeadline();
      sdk.callFunction(fixture.token, &ERC20::approve, fixture.router, uint256_t("1000000"));
      sdk.callFunction(
        fixture.factory, &DEXV2Factory::createPair, fixture.token, fixture.wrapped
      );
      fixture.pair = sdk.callViewFunction(
        fixture.factory, &DEXV2Factory::getPair, fixture.token, fixture.wrapped
      );
      sdk.callFunction(
        fixture.router, seed, &DEXV2Router02::addLiquidityNative,
        fixture.token, seed, uint256_t(0), uint256_t(0), fixture.owner, fixture.deadline
      );
      return fixture;
    }

    // Relay runtime that forwards its own calldata to a target address encoded
    // as the first 20 bytes of calldata, then reports success or reverts. A
    // single deployed relay can therefore act as the intermediary EVM caller
    // for both the pair (approve) and the router (removeLiquidityNative), so
    // msg.sender is a deployed contract address rather than a TestAccount.
    //
    //   CALLDATACOPY(0, 0, CALLDATASIZE)
    //   CALL(GAS, CALLDATALOAD(0) / 2^96, 0, 20, CALLDATASIZE - 20, 0, 0)
    //   ISZERO; JUMPI revert; STOP; JUMPDEST;
    //   RETURNDATACOPY(0, 0, RETURNDATASIZE); REVERT(0, RETURNDATASIZE)
    //
    // The 13-byte PUSH13 operand is 2^96, so dividing the first calldata word
    // (target << 96 | next 12 bytes) by it yields the 20-byte target exactly.
    //
    // A failed CALL bubbles up the callee's revert data instead of reverting
    // with an empty reason. That keeps the router's checked-settlement reason
    // observable through the intermediary caller, so the outer transaction is
    // reported as an included failure rather than an unexplained native fault.
    Bytes checkedSettlementRelayRuntime() {
      return Bytes{
        0x36, 0x60, 0x00, 0x60, 0x00, 0x37,
        0x60, 0x00, 0x60, 0x00,
        0x60, 0x14, 0x36, 0x03,
        0x60, 0x14,
        0x60, 0x00,
        0x6c, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x60, 0x00, 0x35, 0x04,
        0x5a, 0xf1,
        0x15, 0x60, 0x2b, 0x57, 0x00,
        0x5b,
        0x3d, 0x60, 0x00, 0x60, 0x00, 0x3e,
        0x3d, 0x60, 0x00, 0xfd
      };
    }

    Bytes checkedSettlementRelayInput(const Address& target, const Bytes& callData) {
      Bytes input(target.begin(), target.end());
      input.insert(input.end(), callData.begin(), callData.end());
      return input;
    }

    template <typename... Args>
    Bytes checkedSettlementCalldata(const std::string& name, const Args&... args) {
      const auto selector = UintConv::uint32ToBytes(
        ABI::FunctorEncoder::encode<Args...>(name).value
      );
      Bytes data(selector.begin(), selector.end());
      const Bytes encoded = ABI::Encoder::encodeData<Args...>(args...);
      data.insert(data.end(), encoded.begin(), encoded.end());
      return data;
    }

    // Forward calldata to the address in its first 20 bytes and forward the
    // attached native value with CALLVALUE. Empty calldata instead enters a
    // reverting receive frame, so the relay can call a payable router route
    // but cannot accept its refund. The exact-value positive control below
    // proves that forwarding itself succeeds when no refund is due.
    // The forwarding CALL's failure destination is 0x2f; the receive frame's
    // destination is 0x3a. Both propagate failure to the outer transaction.
    Bytes checkedSettlementValueRelayRevertRuntime() {
      return Bytes{
        0x36, 0x15, 0x60, 0x3a, 0x57,
        0x36, 0x60, 0x00, 0x60, 0x00, 0x37,
        0x60, 0x00, 0x60, 0x00,
        0x60, 0x14, 0x36, 0x03,
        0x60, 0x14,
        0x34,
        0x6c, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x60, 0x00, 0x35, 0x04,
        0x5a, 0xf1,
        0x15, 0x60, 0x2f, 0x57, 0x00,
        0x5b,
        0x3d, 0x60, 0x00, 0x60, 0x00, 0x3e,
        0x3d, 0x60, 0x00, 0xfd,
        0x5b, 0x5f, 0x5f, 0xfd
      };
    }

    // Receive frame that forwards its entire call value to a fixed beneficiary
    // and then stops. The dispatched frame reports success, but the intended
    // recipient's balance never grows; only the measured payout can reject it.
    Bytes checkedSettlementForwardingRecipientRuntime() {
      return Bytes{
        0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00,
        0x34,
        0x73,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xbb,
        0x5a, 0xf1, 0x50, 0x00
      };
    }

    // Sends one transaction with a pinned gas limit so an execution-time revert
    // is reported as an included failure instead of surfacing as a preflight
    // gas-estimation exception. Used for expected-failure callback oracles.
    SDKTestSuite::AdvanceChainTxResult runPinnedTx(
      SDKTestSuite& sdk, const TestAccount& signer, const Address& to,
      const uint256_t& value, const Bytes& callData
    ) {
      TxBlock tx(
        to, signer.address, callData,
        sdk.getOptions().getChainID(),
        sdk.getState().getNativeNonce(signer.address),
        value,
        uint256_t(1000000000),
        uint256_t(1000000000),
        uint256_t(9000000),
        signer.privKey
      );
      const auto results = sdk.advanceChainWithStatus({tx});
      REQUIRE(results.size() == 1);
      return results.front();
    }
  }

  TEST_CASE(
    "DEXV2 pair burn rejects one-sided token settlement",
    "[dexv2-checked-settlement]"
  ) {
    SECTION("burn with a no-op true token does not pay only the real side") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementPairBurn"
      );
      Address mock = deployCheckedSettlementNoOpToken(sdk);
      Address real = sdk.deployContract<ERC20>(
        std::string("BurnReal"), std::string("BR"), uint8_t(18), uint256_t("1000000")
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      sdk.callFunction(factory, &DEXV2Factory::createPair, mock, real);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, mock, real);
      sdk.callFunction(real, &ERC20::transfer, pair, uint256_t(2000));
      sdk.callFunction(pair, &DEXV2Pair::mint, pair);
      // mint() is state-changing, so observe the LP supply and the pair's own
      // LP balance instead of decoding a return value the SDK does not expose.
      CHECK(sdk.callViewFunction(pair, &ERC20::totalSupply) == uint256_t(2000));
      uint256_t lpBefore = sdk.callViewFunction(pair, &ERC20::balanceOf, pair);
      CHECK(lpBefore == uint256_t(1000));
      Address recipient = checkedSettlementRecipient();
      uint256_t realBefore = sdk.callViewFunction(real, &ERC20::balanceOf, recipient);
      uint256_t mockBefore = sdk.callViewFunction(mock, &ERC20::balanceOf, recipient);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(pair, &DEXV2Pair::burn, recipient);
      }, "SHORT_TRANSFER");

      // A failed token leg must not burn LP, pay the real side, or move the
      // stored reserves. The mock side cannot deliver, so the whole burn must
      // roll back.
      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, pair) == lpBefore);
      CHECK(sdk.callViewFunction(real, &ERC20::balanceOf, recipient) == realBefore);
      CHECK(sdk.callViewFunction(mock, &ERC20::balanceOf, recipient) == mockBefore);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(2000), uint256_t(2000));
    }
  }

  TEST_CASE(
    "DEXV2 pair swap rejects an undelivered output token",
    "[dexv2-checked-settlement]"
  ) {
    SECTION("swap with a no-op true output token") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementPairSwap"
      );
      Address mock = deployCheckedSettlementNoOpToken(sdk);
      Address real = sdk.deployContract<ERC20>(
        std::string("SwapReal"), std::string("SR"), uint8_t(18), uint256_t("1000000")
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      sdk.callFunction(factory, &DEXV2Factory::createPair, mock, real);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, mock, real);
      sdk.callFunction(real, &ERC20::transfer, pair, uint256_t(2000));
      sdk.callFunction(pair, &DEXV2Pair::sync);
      // Real-side input so the baseline K check is satisfied by the real leg.
      sdk.callFunction(real, &ERC20::transfer, pair, uint256_t(100));
      Address token0 = sdk.callViewFunction(pair, &DEXV2Pair::token0);
      bool mockIsToken0 = (token0 == mock);
      Address recipient = checkedSettlementRecipient();
      uint256_t mockBefore = sdk.callViewFunction(mock, &ERC20::balanceOf, recipient);

      requireCheckedSettlementRejection([&]() {
        if (mockIsToken0) {
          sdk.callFunction(pair, &DEXV2Pair::swap, uint256_t(50), uint256_t(0), recipient);
        } else {
          sdk.callFunction(pair, &DEXV2Pair::swap, uint256_t(0), uint256_t(50), recipient);
        }
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(mock, &ERC20::balanceOf, recipient) == mockBefore);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(2000), uint256_t(2000));
    }
  }

  TEST_CASE(
    "DEXV2 pair skim rejects an undelivered excess token",
    "[dexv2-checked-settlement]"
  ) {
    SECTION("skim with a no-op true token does not silently succeed") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementPairSkim"
      );
      Address realA = sdk.deployContract<ERC20>(
        std::string("SkimA"), std::string("SKA"), uint8_t(18), uint256_t("1000000")
      );
      Address realB = sdk.deployContract<ERC20>(
        std::string("SkimB"), std::string("SKB"), uint8_t(18), uint256_t("1000000")
      );
      Address pair = sdk.deployContract<DEXV2Pair>();
      sdk.callFunction(pair, &DEXV2Pair::initialize, realA, realB);
      Address token0 = sdk.callViewFunction(pair, &DEXV2Pair::token0);
      Address token1 = sdk.callViewFunction(pair, &DEXV2Pair::token1);
      sdk.callFunction(token0, &ERC20::transfer, pair, uint256_t(1000));
      sdk.callFunction(token1, &ERC20::transfer, pair, uint256_t(1000));
      sdk.callFunction(pair, &DEXV2Pair::sync);
      Address mock0 = deployCheckedSettlementNoOpToken(sdk);
      Address mock1 = deployCheckedSettlementNoOpToken(sdk);
      // initialize() is callable by the pair's factory_, which is the chain
      // owner for a standalone pair. Stored reserves stay at the real seed while
      // both token calls now hit the constant-balance no-op contracts.
      sdk.callFunction(pair, &DEXV2Pair::initialize, mock0, mock1);
      Address mockToken0 = sdk.callViewFunction(pair, &DEXV2Pair::token0);
      Address mockToken1 = sdk.callViewFunction(pair, &DEXV2Pair::token1);
      // initialize() may store the two addresses in either order; both legs are
      // the constant-balance no-op token, so assert membership rather than order.
      CHECK((mockToken0 == mock0 || mockToken0 == mock1));
      CHECK((mockToken1 == mock0 || mockToken1 == mock1));
      CHECK(mockToken0 != mockToken1);
      Address recipient = checkedSettlementRecipient();
      uint256_t mock0Before = sdk.callViewFunction(mock0, &ERC20::balanceOf, recipient);
      uint256_t mock1Before = sdk.callViewFunction(mock1, &ERC20::balanceOf, recipient);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(pair, &DEXV2Pair::skim, recipient);
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(mock0, &ERC20::balanceOf, recipient) == mock0Before);
      CHECK(sdk.callViewFunction(mock1, &ERC20::balanceOf, recipient) == mock1Before);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(1000), uint256_t(1000));
    }
  }

  TEST_CASE(
    "DEXV2 reserve guard is isolated from token failures",
    "[dexv2-checked-settlement]"
  ) {
    SECTION("reserve guard rejects before any token leg is attempted") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementReserveGuard"
      );
      OutputGuardContext context = deployOutputGuardPair(sdk, "ReserveGuard");
      seedAndArmOutputGuardSentinels(sdk, context, uint256_t(1000), uint256_t(1000));
      // The sentinels revert on any call. A swap that reached _safeTransfer
      // would surface an EVM failure instead of the pair's own guard reason, so
      // observing INSUFFICIENT_LIQUIDITY proves the reserve guard fired first.
      requireOutputGuardSentinelRejection(
        sdk, context.pair, uint256_t(1000), uint256_t(0),
        uint256_t(1000), uint256_t(1000)
      );
    }
  }

  TEST_CASE(
    "DEXV2 router rejects one-sided token settlement",
    "[dexv2-checked-settlement]"
  ) {
    SECTION("addLiquidity rejects a token pull that moves nothing") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementAddLiquidity"
      );
      Address tokenA = deployCheckedSettlementNoOpToken(sdk);
      Address tokenB = deployCheckedSettlementNoOpToken(sdk);
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, Address());
      Address owner = sdk.getChainOwnerAccount().address;
      uint256_t deadline = checkedSettlementDeadline();
      sdk.callFunction(factory, &DEXV2Factory::createPair, tokenA, tokenB);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(router, &DEXV2Router02::addLiquidity,
          tokenA, tokenB, uint256_t(2000), uint256_t(2000),
          uint256_t(0), uint256_t(0), owner, deadline);
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == uint256_t(0));
      checkCheckedSettlementReserves(sdk, pair, uint256_t(0), uint256_t(0));
    }

    SECTION("addLiquidityNative rejects a token pull that moves nothing") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementAddLiquidityNative"
      );
      Address mock = deployCheckedSettlementNoOpToken(sdk);
      Address wrapped = sdk.deployContract<NativeWrapper>(
        std::string("AddLiquidityWrapped"), std::string("ALW"), uint8_t(18)
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;
      uint256_t deadline = checkedSettlementDeadline();
      sdk.callFunction(factory, &DEXV2Factory::createPair, mock, wrapped);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, mock, wrapped);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(router, uint256_t(2000), &DEXV2Router02::addLiquidityNative,
          mock, uint256_t(2000), uint256_t(0), uint256_t(0), owner, deadline);
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == uint256_t(0));
      checkCheckedSettlementReserves(sdk, pair, uint256_t(0), uint256_t(0));
    }

    SECTION("removeLiquidity rejects an underlying burn that short-delivers") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementRemoveLiquidity"
      );
      Address mock = deployCheckedSettlementNoOpToken(sdk);
      Address real = sdk.deployContract<ERC20>(
        std::string("RemoveReal"), std::string("RR"), uint8_t(18), uint256_t("1000000")
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, Address());
      Address owner = sdk.getChainOwnerAccount().address;
      uint256_t deadline = checkedSettlementDeadline();
      sdk.callFunction(factory, &DEXV2Factory::createPair, mock, real);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, mock, real);
      sdk.callFunction(real, &ERC20::transfer, pair, uint256_t(2000));
      sdk.callFunction(pair, &DEXV2Pair::mint, owner);
      uint256_t lp = sdk.callViewFunction(pair, &ERC20::balanceOf, owner);
      CHECK(lp == uint256_t(1000));
      sdk.callFunction(pair, &ERC20::approve, router, lp);
      Address recipient = checkedSettlementRecipient();
      uint256_t realBefore = sdk.callViewFunction(real, &ERC20::balanceOf, recipient);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(router, &DEXV2Router02::removeLiquidity,
          mock, real, lp, uint256_t(0), uint256_t(0), recipient, deadline);
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == lp);
      CHECK(sdk.callViewFunction(real, &ERC20::balanceOf, recipient) == realBefore);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("removeLiquidityNative rejects an underlying burn that short-delivers") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementRemoveLiquidityNative"
      );
      Address mock = deployCheckedSettlementNoOpToken(sdk);
      Address wrapped = sdk.deployContract<NativeWrapper>(
        std::string("RemoveWrapped"), std::string("RMW"), uint8_t(18)
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;
      uint256_t deadline = checkedSettlementDeadline();
      sdk.callFunction(factory, &DEXV2Factory::createPair, mock, wrapped);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, mock, wrapped);
      sdk.callFunction(wrapped, &NativeWrapper::deposit, uint256_t(2000));
      sdk.callFunction(wrapped, &ERC20::transfer, pair, uint256_t(2000));
      sdk.callFunction(pair, &DEXV2Pair::mint, owner);
      uint256_t lp = sdk.callViewFunction(pair, &ERC20::balanceOf, owner);
      CHECK(lp == uint256_t(1000));
      sdk.callFunction(pair, &ERC20::approve, router, lp);
      Address recipient = checkedSettlementRecipient();
      uint256_t nativeBefore = sdk.getNativeBalance(recipient);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(router, &DEXV2Router02::removeLiquidityNative,
          mock, lp, uint256_t(0), uint256_t(0), recipient, deadline);
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == lp);
      CHECK(sdk.getNativeBalance(recipient) == nativeBefore);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("swapExactTokensForTokens rejects a failed input leg") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapExactTokensForTokens"
      );
      CheckedSettlementMockPair context = deployCheckedSettlementMockPair(
        sdk, false, uint256_t(2000), uint256_t(100)
      );
      std::vector<Address> path = {context.mock, context.other};
      Address recipient = checkedSettlementRecipient();
      uint256_t recipientBefore = sdk.callViewFunction(
        context.other, &ERC20::balanceOf, recipient
      );

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(context.router, &DEXV2Router02::swapExactTokensForTokens,
          uint256_t(100), uint256_t(0), path, recipient, checkedSettlementDeadline());
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(context.other, &ERC20::balanceOf, recipient) == recipientBefore);
      checkCheckedSettlementReserves(sdk, context.pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("swapExactTokensForTokens rejects a failed output leg") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapExactTokensForTokensOutput"
      );
      CheckedSettlementMockPair context = deployCheckedSettlementMockPair(
        sdk, false, uint256_t(2000), uint256_t(0)
      );
      std::vector<Address> path = {context.other, context.mock};
      Address recipient = checkedSettlementRecipient();
      Address owner = sdk.getChainOwnerAccount().address;
      sdk.callFunction(context.other, &ERC20::approve, context.router, uint256_t(1000));
      uint256_t ownerBefore = sdk.callViewFunction(context.other, &ERC20::balanceOf, owner);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(context.router, &DEXV2Router02::swapExactTokensForTokens,
          uint256_t(100), uint256_t(0), path, recipient, checkedSettlementDeadline());
      }, "SHORT_TRANSFER");

      // The failed output leg rolled the whole call back: the real input token
      // was not spent and the stored reserves were not rewritten.
      CHECK(sdk.callViewFunction(context.other, &ERC20::balanceOf, owner) == ownerBefore);
      checkCheckedSettlementReserves(sdk, context.pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("swapTokensForExactTokens rejects a failed output leg") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapTokensForExactTokensOutput"
      );
      CheckedSettlementMockPair context = deployCheckedSettlementMockPair(
        sdk, false, uint256_t(2000), uint256_t(0)
      );
      std::vector<Address> path = {context.other, context.mock};
      Address recipient = checkedSettlementRecipient();
      Address owner = sdk.getChainOwnerAccount().address;
      sdk.callFunction(context.other, &ERC20::approve, context.router, uint256_t(1000));
      uint256_t ownerBefore = sdk.callViewFunction(context.other, &ERC20::balanceOf, owner);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(context.router, &DEXV2Router02::swapTokensForExactTokens,
          uint256_t(90), uint256_t(1000), path, recipient, checkedSettlementDeadline());
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(context.other, &ERC20::balanceOf, owner) == ownerBefore);
      checkCheckedSettlementReserves(sdk, context.pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("swapTokensForExactTokens rejects a failed input leg") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapTokensForExactTokens"
      );
      CheckedSettlementMockPair context = deployCheckedSettlementMockPair(
        sdk, false, uint256_t(2000), uint256_t(100)
      );
      std::vector<Address> path = {context.mock, context.other};
      Address recipient = checkedSettlementRecipient();
      uint256_t recipientBefore = sdk.callViewFunction(
        context.other, &ERC20::balanceOf, recipient
      );

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(context.router, &DEXV2Router02::swapTokensForExactTokens,
          uint256_t(90), uint256_t(1000), path, recipient, checkedSettlementDeadline());
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(context.other, &ERC20::balanceOf, recipient) == recipientBefore);
      checkCheckedSettlementReserves(sdk, context.pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("swapExactTokensForNative rejects a failed input leg") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapExactTokensForNative"
      );
      CheckedSettlementMockPair context = deployCheckedSettlementMockPair(
        sdk, true, uint256_t(2000), uint256_t(100)
      );
      std::vector<Address> path = {context.mock, context.other};
      Address recipient = checkedSettlementRecipient();
      uint256_t nativeBefore = sdk.getNativeBalance(recipient);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(context.router, &DEXV2Router02::swapExactTokensForNative,
          uint256_t(100), uint256_t(0), path, recipient, checkedSettlementDeadline());
      }, "SHORT_TRANSFER");

      CHECK(sdk.getNativeBalance(recipient) == nativeBefore);
      checkCheckedSettlementReserves(sdk, context.pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("swapTokensForExactNative rejects a failed input leg") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapTokensForExactNative"
      );
      CheckedSettlementMockPair context = deployCheckedSettlementMockPair(
        sdk, true, uint256_t(2000), uint256_t(100)
      );
      std::vector<Address> path = {context.mock, context.other};
      Address recipient = checkedSettlementRecipient();
      uint256_t nativeBefore = sdk.getNativeBalance(recipient);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(context.router, &DEXV2Router02::swapTokensForExactNative,
          uint256_t(90), uint256_t(1000), path, recipient, checkedSettlementDeadline());
      }, "SHORT_TRANSFER");

      CHECK(sdk.getNativeBalance(recipient) == nativeBefore);
      checkCheckedSettlementReserves(sdk, context.pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("swapExactNativeForTokens rejects an undelivered output leg") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapExactNativeForTokens"
      );
      CheckedSettlementMockPair context = deployCheckedSettlementMockPair(
        sdk, true, uint256_t(2000), uint256_t(0)
      );
      std::vector<Address> path = {context.other, context.mock};
      Address recipient = checkedSettlementRecipient();
      uint256_t mockBefore = sdk.callViewFunction(context.mock, &ERC20::balanceOf, recipient);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(context.router, uint256_t(100),
          &DEXV2Router02::swapExactNativeForTokens,
          uint256_t(0), path, recipient, checkedSettlementDeadline());
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(context.mock, &ERC20::balanceOf, recipient) == mockBefore);
      checkCheckedSettlementReserves(sdk, context.pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("swapNativeForExactTokens rejects an undelivered output leg") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapNativeForExactTokens"
      );
      CheckedSettlementMockPair context = deployCheckedSettlementMockPair(
        sdk, true, uint256_t(2000), uint256_t(0)
      );
      std::vector<Address> path = {context.other, context.mock};
      Address recipient = checkedSettlementRecipient();
      uint256_t mockBefore = sdk.callViewFunction(context.mock, &ERC20::balanceOf, recipient);

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(context.router, uint256_t(1000),
          &DEXV2Router02::swapNativeForExactTokens,
          uint256_t(90), uint256_t(1000), path, recipient, checkedSettlementDeadline());
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(context.mock, &ERC20::balanceOf, recipient) == mockBefore);
      checkCheckedSettlementReserves(sdk, context.pair, uint256_t(2000), uint256_t(2000));
    }
  }

  TEST_CASE(
    "DEXV2 checked settlement blocks reentrant short delivery",
    "[dexv2-checked-settlement]"
  ) {
    SECTION("burn with a reentrant no-op token rejects without effects") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementReentrantBurn"
      );
      Address reentrant = deployCheckedSettlementReentrantToken(sdk);
      Address real = sdk.deployContract<ERC20>(
        std::string("ReentrantReal"), std::string("RER"), uint8_t(18), uint256_t("1000000")
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      sdk.callFunction(factory, &DEXV2Factory::createPair, reentrant, real);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, reentrant, real);
      sdk.callFunction(real, &ERC20::transfer, pair, uint256_t(2000));
      sdk.callFunction(pair, &DEXV2Pair::mint, pair);
      uint256_t lpBefore = sdk.callViewFunction(pair, &ERC20::balanceOf, pair);
      Address recipient = checkedSettlementRecipient();
      uint256_t realBefore = sdk.callViewFunction(real, &ERC20::balanceOf, recipient);

      // The token re-enters the pair with the getReserves() view selector during
      // transfer. That callback succeeds, but the token ignores it and still
      // moves nothing. Only the debit/credit measurement can tell that nothing
      // settled.
      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(pair, &DEXV2Pair::burn, recipient);
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, pair) == lpBefore);
      CHECK(sdk.callViewFunction(real, &ERC20::balanceOf, recipient) == realBefore);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(2000), uint256_t(2000));
    }

    SECTION("burn with a state-changing reentrant no-op token rejects without effects") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementReentrantSyncBurn"
      );
      Address reentrant = deployCheckedSettlementReentrantSyncToken(sdk);
      Address real = sdk.deployContract<ERC20>(
        std::string("ReentrantSyncReal"), std::string("RSR"), uint8_t(18),
        uint256_t("1000000")
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      sdk.callFunction(factory, &DEXV2Factory::createPair, reentrant, real);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, reentrant, real);
      sdk.callFunction(real, &ERC20::transfer, pair, uint256_t(2000));
      sdk.callFunction(pair, &DEXV2Pair::mint, pair);
      uint256_t lpBefore = sdk.callViewFunction(pair, &ERC20::balanceOf, pair);
      Address recipient = checkedSettlementRecipient();
      uint256_t realBefore = sdk.callViewFunction(real, &ERC20::balanceOf, recipient);

      // The token re-enters the pair through the state-changing sync() entry
      // point while burn() holds the pair lock. The nested sync is rejected by
      // the pair reentrancy guard, but the token swallows that failure and
      // returns canonical true without moving value. The dispatcher records
      // the nested C++ revert and surfaces the outer burn as a generic revert
      // message, so the exact SHORT_TRANSFER reason is masked here; the
      // read-only reentrant case above still asserts that reason. This section
      // therefore asserts the observable outcome: the burn is rejected and no
      // LP, token or reserve state changes.
      bool rejected = false;
      std::string message;
      try {
        sdk.callFunction(pair, &DEXV2Pair::burn, recipient);
      } catch (const std::exception& error) {
        rejected = true;
        message = error.what();
      }
      CAPTURE(message);
      CHECK(rejected);

      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, pair) == lpBefore);
      CHECK(sdk.callViewFunction(real, &ERC20::balanceOf, recipient) == realBefore);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(2000), uint256_t(2000));
    }
  }

  TEST_CASE(
    "DEXV2 checked settlement positive controls",
    "[dexv2-checked-settlement]"
  ) {
    SECTION("pair burn, swap and skim deliver exactly and conserve reserves") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementPairPositive"
      );
      Address tokenA = sdk.deployContract<ERC20>(
        std::string("PosA"), std::string("PSA"), uint8_t(18), uint256_t("1000000")
      );
      Address tokenB = sdk.deployContract<ERC20>(
        std::string("PosB"), std::string("PSB"), uint8_t(18), uint256_t("1000000")
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      sdk.callFunction(factory, &DEXV2Factory::createPair, tokenA, tokenB);
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);
      sdk.callFunction(tokenA, &ERC20::transfer, pair, uint256_t(10000));
      sdk.callFunction(tokenB, &ERC20::transfer, pair, uint256_t(10000));
      sdk.callFunction(pair, &DEXV2Pair::mint, pair);
      // sqrt(10000 * 10000) = 10000, minus the permanently locked 1000.
      CHECK(sdk.callViewFunction(pair, &ERC20::totalSupply) == uint256_t(10000));
      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, pair) == uint256_t(9000));
      checkCheckedSettlementReserves(sdk, pair, uint256_t(10000), uint256_t(10000));

      Address burnRecipient = checkedSettlementRecipient();
      sdk.callFunction(pair, &DEXV2Pair::burn, burnRecipient);
      // The burn must deliver exactly the measured share to the recipient and
      // leave the pair holding exactly the remainder.
      CHECK(sdk.callViewFunction(tokenA, &ERC20::balanceOf, burnRecipient) == uint256_t(9000));
      CHECK(sdk.callViewFunction(tokenB, &ERC20::balanceOf, burnRecipient) == uint256_t(9000));
      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, pair) == uint256_t(0));
      CHECK(sdk.callViewFunction(tokenA, &ERC20::balanceOf, pair) == uint256_t(1000));
      CHECK(sdk.callViewFunction(tokenB, &ERC20::balanceOf, pair) == uint256_t(1000));
      checkCheckedSettlementReserves(sdk, pair, uint256_t(1000), uint256_t(1000));

      Address token0 = sdk.callViewFunction(pair, &DEXV2Pair::token0);
      Address token1 = sdk.callViewFunction(pair, &DEXV2Pair::token1);
      sdk.callFunction(token0, &ERC20::transfer, pair, uint256_t(1000));
      Address swapRecipient = Address(bytes::hex("0x00000000000000000000000000000000000000bb"));
      sdk.callFunction(pair, &DEXV2Pair::swap, uint256_t(0), uint256_t(400), swapRecipient);
      CHECK(sdk.callViewFunction(token1, &ERC20::balanceOf, swapRecipient) == uint256_t(400));
      checkCheckedSettlementReserves(sdk, pair, uint256_t(2000), uint256_t(600));

      Address skimRecipient = Address(bytes::hex("0x00000000000000000000000000000000000000cc"));
      sdk.callFunction(token0, &ERC20::transfer, pair, uint256_t(50));
      sdk.callFunction(pair, &DEXV2Pair::skim, skimRecipient);
      CHECK(sdk.callViewFunction(token0, &ERC20::balanceOf, skimRecipient) == uint256_t(50));
      checkCheckedSettlementReserves(sdk, pair, uint256_t(2000), uint256_t(600));
    }

    SECTION("router addLiquidity, removeLiquidity and swap deliver exact amounts") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementRouterPositive"
      );
      Address tokenA = sdk.deployContract<ERC20>(
        std::string("RouterPosA"), std::string("RPA"), uint8_t(18), uint256_t("1000000")
      );
      Address tokenB = sdk.deployContract<ERC20>(
        std::string("RouterPosB"), std::string("RPB"), uint8_t(18), uint256_t("1000000")
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, Address());
      Address owner = sdk.getChainOwnerAccount().address;
      uint256_t deadline = checkedSettlementDeadline();
      sdk.callFunction(tokenA, &ERC20::approve, router, uint256_t("1000000"));
      sdk.callFunction(tokenB, &ERC20::approve, router, uint256_t("1000000"));

      sdk.callFunction(
        router, &DEXV2Router02::addLiquidity,
        tokenA, tokenB, uint256_t(10000), uint256_t(10000),
        uint256_t(0), uint256_t(0), owner, deadline
      );
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(10000), uint256_t(10000));
      CHECK(sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner) == uint256_t(990000));
      CHECK(sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner) == uint256_t(990000));
      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == uint256_t(9000));

      uint256_t lp = sdk.callViewFunction(pair, &ERC20::balanceOf, owner);
      sdk.callFunction(pair, &ERC20::approve, router, lp);
      sdk.callFunction(
        router, &DEXV2Router02::removeLiquidity,
        tokenA, tokenB, lp, uint256_t(0), uint256_t(0), owner, deadline
      );
      CHECK(sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner) == uint256_t(999000));
      CHECK(sdk.callViewFunction(tokenB, &ERC20::balanceOf, owner) == uint256_t(999000));
      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == uint256_t(0));
      checkCheckedSettlementReserves(sdk, pair, uint256_t(1000), uint256_t(1000));

      // Re-seed to 10000/10000 and swap an exact input for an exact output.
      sdk.callFunction(tokenA, &ERC20::transfer, pair, uint256_t(9000));
      sdk.callFunction(tokenB, &ERC20::transfer, pair, uint256_t(9000));
      sdk.callFunction(pair, &DEXV2Pair::sync);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(10000), uint256_t(10000));
      Address token0 = sdk.callViewFunction(pair, &DEXV2Pair::token0);
      Address token1 = sdk.callViewFunction(pair, &DEXV2Pair::token1);
      Address swapRecipient = Address(bytes::hex("0x00000000000000000000000000000000000000dd"));
      std::vector<Address> path = {token0, token1};
      sdk.callFunction(token0, &ERC20::approve, router, uint256_t(1000));
      uint256_t recipientBefore = sdk.callViewFunction(token1, &ERC20::balanceOf, swapRecipient);
      uint256_t inputBefore = sdk.callViewFunction(token0, &ERC20::balanceOf, owner);
      sdk.callFunction(
        router, &DEXV2Router02::swapExactTokensForTokens,
        uint256_t(1000), uint256_t(0), path, swapRecipient, deadline
      );
      const uint256_t delivered = sdk.callViewFunction(
        token1, &ERC20::balanceOf, swapRecipient
      ) - recipientBefore;
      CHECK(delivered > uint256_t(0));
      CHECK(sdk.callViewFunction(token0, &ERC20::balanceOf, owner) == inputBefore - uint256_t(1000));
      checkCheckedSettlementReserves(
        sdk, pair, uint256_t(11000), uint256_t(10000) - delivered
      );
    }
  }

  TEST_CASE(
    "DEXV2 checked settlement native-family positive controls",
    "[dexv2-checked-settlement]"
  ) {
    SECTION("removeLiquidityNative pays the caller-supplied recipient both legs") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementNativeRemovePositive"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "NativeRemove", uint256_t(10000)
      );
      checkCheckedSettlementReserves(
        sdk, fixture.pair, uint256_t(10000), uint256_t(10000)
      );
      uint256_t lp = sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner);
      CHECK(lp == uint256_t(9000));
      sdk.callFunction(fixture.pair, &ERC20::approve, fixture.router, lp);
      Address recipient = checkedSettlementRecipient();
      uint256_t tokenBefore = sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient);
      uint256_t nativeBefore = sdk.getNativeBalance(recipient);
      sdk.callFunction(
        fixture.router, &DEXV2Router02::removeLiquidityNative,
        fixture.token, lp, uint256_t(0), uint256_t(0), recipient, fixture.deadline
      );
      // Both halves go to the caller-supplied `to`, not to the caller. This
      // pins the intended recipient routing for a plain-ledger recipient; the
      // checked helper additionally rejects a recipient whose measured native
      // balance does not grow by the withdrawn amount (the forwarding-recipient
      // case is the regression check for that settlement invariant).
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == tokenBefore + uint256_t(9000));
      CHECK(sdk.getNativeBalance(recipient) == nativeBefore + uint256_t(9000));
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner)
        == uint256_t(0));
      checkCheckedSettlementReserves(
        sdk, fixture.pair, uint256_t(1000), uint256_t(1000)
      );
    }

    SECTION("swapExactNativeForTokens delivers the measured output to the recipient") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapExactNativePositive"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "SwapExactNative", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.wrapped, fixture.token};
      uint256_t tokenBefore = sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient);
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      sdk.callFunction(
        fixture.router, uint256_t(1000), &DEXV2Router02::swapExactNativeForTokens,
        uint256_t(0), path, recipient, fixture.deadline
      );
      uint256_t delivered = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      ) - tokenBefore;
      CHECK(delivered > uint256_t(0));
      // The output went to `to`, not to the caller.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(11000));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(10000) - delivered);
    }

    SECTION("swapTokensForExactNative delivers exactly the requested native") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapTokensForExactNativePositive"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "SwapExactNativeOut", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.token, fixture.wrapped};
      uint256_t nativeBefore = sdk.getNativeBalance(recipient);
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      sdk.callFunction(
        fixture.router, &DEXV2Router02::swapTokensForExactNative,
        uint256_t(1000), uint256_t(10000), path, recipient, fixture.deadline
      );
      CHECK(sdk.getNativeBalance(recipient) == nativeBefore + uint256_t(1000));
      uint256_t spent = ownerTokenBefore - sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      CHECK(spent > uint256_t(0));
      CHECK(spent <= uint256_t(10000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(9000));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(10000) + spent);
    }

    SECTION("swapExactTokensForNative delivers the measured native to the recipient") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapExactTokensForNativePositive"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "SwapExactNativeOut", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.token, fixture.wrapped};
      uint256_t nativeBefore = sdk.getNativeBalance(recipient);
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      sdk.callFunction(
        fixture.router, &DEXV2Router02::swapExactTokensForNative,
        uint256_t(1000), uint256_t(0), path, recipient, fixture.deadline
      );
      uint256_t received = sdk.getNativeBalance(recipient) - nativeBefore;
      CHECK(received > uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore - uint256_t(1000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(10000) - received);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(11000));
    }

    SECTION("swapNativeForExactTokens delivers exactly the requested tokens") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapNativeForExactPositive"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "SwapNativeExact", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.wrapped, fixture.token};
      uint256_t tokenBefore = sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient);
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      sdk.callFunction(
        fixture.router, uint256_t(10000), &DEXV2Router02::swapNativeForExactTokens,
        uint256_t(1000), uint256_t(10000), path, recipient, fixture.deadline
      );
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == tokenBefore + uint256_t(1000));
      // Native input, so the caller's token balance is untouched.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(9000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        > uint256_t(10000));
    }

    SECTION("swapTokensForExactTokens delivers exactly the requested tokens") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementSwapTokensForExactTokensPositive"
      );
      Address tokenA = sdk.deployContract<ERC20>(
        std::string("ExactPosA"), std::string("EPA"), uint8_t(18), uint256_t("1000000")
      );
      Address tokenB = sdk.deployContract<ERC20>(
        std::string("ExactPosB"), std::string("EPB"), uint8_t(18), uint256_t("1000000")
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, Address());
      Address owner = sdk.getChainOwnerAccount().address;
      uint256_t deadline = checkedSettlementDeadline();
      sdk.callFunction(tokenA, &ERC20::approve, router, uint256_t("1000000"));
      sdk.callFunction(tokenB, &ERC20::approve, router, uint256_t("1000000"));
      sdk.callFunction(
        router, &DEXV2Router02::addLiquidity,
        tokenA, tokenB, uint256_t(10000), uint256_t(10000),
        uint256_t(0), uint256_t(0), owner, deadline
      );
      Address pair = sdk.callViewFunction(factory, &DEXV2Factory::getPair, tokenA, tokenB);
      Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {tokenA, tokenB};
      uint256_t recipientBefore = sdk.callViewFunction(tokenB, &ERC20::balanceOf, recipient);
      uint256_t ownerABefore = sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      sdk.callFunction(
        router, &DEXV2Router02::swapTokensForExactTokens,
        uint256_t(1000), uint256_t(10000), path, recipient, deadline
      );
      CHECK(sdk.callViewFunction(tokenB, &ERC20::balanceOf, recipient)
        == recipientBefore + uint256_t(1000));
      uint256_t spent = ownerABefore - sdk.callViewFunction(tokenA, &ERC20::balanceOf, owner);
      CHECK(spent > uint256_t(0));
      CHECK(sdk.callViewFunction(tokenB, &ERC20::balanceOf, pair) == uint256_t(9000));
      CHECK(sdk.callViewFunction(tokenA, &ERC20::balanceOf, pair)
        == uint256_t(10000) + spent);
    }

    SECTION("addLiquidityNative mints and delivers exact LP to the recipient") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementAddLiquidityNativePositive"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "AddLiquidityNativePositive", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      uint256_t ownerLpBefore = sdk.callViewFunction(
        fixture.pair, &ERC20::balanceOf, fixture.owner
      );
      uint256_t recipientLpBefore = sdk.callViewFunction(
        fixture.pair, &ERC20::balanceOf, recipient
      );
      uint256_t pairTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.pair
      );
      uint256_t pairWrappedBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.pair
      );
      uint256_t totalSupplyBefore = sdk.callViewFunction(
        fixture.pair, &ERC20::totalSupply
      );
      sdk.callFunction(
        fixture.router, uint256_t(5000), &DEXV2Router02::addLiquidityNative,
        fixture.token, uint256_t(5000), uint256_t(0), uint256_t(0),
        recipient, fixture.deadline
      );
      // The caller's token balance must be debited exactly the measured pull,
      // and that measured pull must land in the pair. The wrapped-native leg
      // must be the measured deposit, not a nominal amount.
      uint256_t tokenPulled = ownerTokenBefore - sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      CHECK(tokenPulled == uint256_t(5000));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == pairTokenBefore + tokenPulled);
      uint256_t nativeDeposited = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.pair
      ) - pairWrappedBefore;
      CHECK(nativeDeposited == uint256_t(5000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.router)
        == uint256_t(0));
      checkCheckedSettlementReserves(
        sdk, fixture.pair, uint256_t(10000) + tokenPulled,
        uint256_t(10000) + nativeDeposited
      );
      // LP must be minted from the measured deltas and delivered to the
      // caller-supplied recipient, never to the caller.
      uint256_t minted = sdk.callViewFunction(fixture.pair, &ERC20::totalSupply)
        - totalSupplyBefore;
      CHECK(minted == uint256_t(5000));
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, recipient)
        == recipientLpBefore + minted);
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner)
        == ownerLpBefore);
    }

    SECTION("addLiquidityNative refunds native dust while settling only the measured deposit") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testCheckedSettlementAddLiquidityNativeDust"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "AddLiquidityNativeDust", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      uint256_t pairTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.pair
      );
      uint256_t pairWrappedBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.pair
      );
      uint256_t recipientLpBefore = sdk.callViewFunction(
        fixture.pair, &ERC20::balanceOf, recipient
      );
      uint256_t ownerNativeBefore = sdk.getNativeBalance(fixture.owner);
      Hash addLiqTx = sdk.callFunction(
        fixture.router, uint256_t(6000), &DEXV2Router02::addLiquidityNative,
        fixture.token, uint256_t(5000), uint256_t(0), uint256_t(0),
        recipient, fixture.deadline
      );
      auto addLiqTxInfo = sdk.getTx(addLiqTx);
      auto addLiqTxObj = *addLiqTxInfo.txBlockPtr;
      uint256_t gasUsed = sdk.getStorage().getTxAdditionalData(addLiqTx)->gasUsed
        * addLiqTxObj.getMaxFeePerGas();
      // Exactly the measured 5000 native was deposited; the 1000 excess was
      // refunded, so the caller only loses the deposit plus gas.
      CHECK(sdk.getNativeBalance(fixture.owner)
        == ownerNativeBefore - gasUsed - uint256_t(5000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == pairWrappedBefore + uint256_t(5000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.router)
        == uint256_t(0));
      uint256_t tokenPulled = ownerTokenBefore - sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      CHECK(tokenPulled == uint256_t(5000));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == pairTokenBefore + tokenPulled);
      checkCheckedSettlementReserves(
        sdk, fixture.pair, uint256_t(10000) + tokenPulled, uint256_t(15000)
      );
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, recipient)
        == recipientLpBefore + uint256_t(5000));
    }
  }

  TEST_CASE(
    "DEXV2 removeLiquidityNative settles the native leg to the exact recipient",
    "[dexv2-remove-liquidity-native-recipient]"
  ) {
    // The native leg of removeLiquidityNative must reach the caller-supplied
    // `to` and must actually settle there: the recipient's measured native
    // balance has to grow by exactly the withdrawn amount. A recipient whose
    // receive frame reports success but forwards or swallows the value leaves
    // the recipient with nothing, so it must be rejected and the whole
    // withdrawal rolled back (LP, token leg, native leg and reserves together).
    //
    // Sections below cover every recipient kind the dispatch can reach: an
    // account without code (plain ledger credit), an EVM contract that retains
    // the value (exactly one receive frame), and an EVM contract that forwards
    // the value (the regression check: the baseline `sendTokens` accepts the
    // frame's success and silently misdelivers, while the checked helper
    // rejects it). The last section pins the token-leg rejection atomicity that
    // must keep holding alongside the native-leg check.

    SECTION("EOA recipient receives both legs exactly once") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testRemoveLiquidityNativeRecipientEoa"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "RecipientEoa", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      uint256_t lp = sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner);
      CHECK(lp == uint256_t(9000));
      sdk.callFunction(fixture.pair, &ERC20::approve, fixture.router, lp);
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      uint256_t recipientNativeBefore = sdk.getNativeBalance(recipient);
      uint256_t routerNativeBefore = sdk.getNativeBalance(fixture.router);

      sdk.callFunction(
        fixture.router, &DEXV2Router02::removeLiquidityNative,
        fixture.token, lp, uint256_t(0), uint256_t(0), recipient, fixture.deadline
      );

      // Both measured legs land on `to`, never on the caller.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore + uint256_t(9000));
      CHECK(sdk.getNativeBalance(recipient) == recipientNativeBefore + uint256_t(9000));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore);
      // The router keeps nothing: the whole withdrawn native leg was delivered.
      CHECK(sdk.getNativeBalance(fixture.router) == routerNativeBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.router)
        == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.router)
        == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner)
        == uint256_t(0));
      checkCheckedSettlementReserves(sdk, fixture.pair, uint256_t(1000), uint256_t(1000));
    }

    SECTION("EVM recipient that retains the value is paid exactly once") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testRemoveLiquidityNativeRecipientEvmRetains"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "RecipientEvm", uint256_t(10000)
      );
      // The receive frame increments SLOAD(0) and reverts unless the
      // incremented counter equals one, so it succeeds exactly once and any
      // second dispatch of the same value reverts the whole withdrawal. The
      // frame retains the transferred value, so the checked delta is exact.
      Address recipient = sdk.deployBytecode(checkedSettlementInitCode(Hex::toBytes(
        "0x6000546001018060005560011460155760006000fd5b00"
      )));
      uint256_t lp = sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner);
      CHECK(lp == uint256_t(9000));
      sdk.callFunction(fixture.pair, &ERC20::approve, fixture.router, lp);

      sdk.callFunction(
        fixture.router, &DEXV2Router02::removeLiquidityNative,
        fixture.token, lp, uint256_t(0), uint256_t(0), recipient, fixture.deadline
      );

      // Fresh contract account: the only native it can hold is the payout.
      CHECK(sdk.getNativeBalance(recipient) == uint256_t(9000));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == uint256_t(9000));
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner)
        == uint256_t(0));
      checkCheckedSettlementReserves(sdk, fixture.pair, uint256_t(1000), uint256_t(1000));
    }

    SECTION("EVM recipient that forwards the value is rejected atomically") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testRemoveLiquidityNativeRecipientForwards"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "RecipientForward", uint256_t(10000)
      );
      // The receive frame forwards its entire call value to a fixed
      // beneficiary and then stops. The intended recipient therefore keeps
      // nothing even though the dispatched frame reports success.
      // PUSH1 0 (x4), CALLVALUE, PUSH20 beneficiary, GAS, CALL, POP, STOP:
      // forwards the whole received value and then reports success.
      const Bytes forwardingRuntime{
        0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00,
        0x34,
        0x73,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xbb,
        0x5a, 0xf1, 0x50, 0x00
      };
      Address recipient = sdk.deployBytecode(checkedSettlementInitCode(forwardingRuntime));
      Address beneficiary = Address(
        bytes::hex("0x00000000000000000000000000000000000000bb")
      );
      uint256_t lp = sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner);
      CHECK(lp == uint256_t(9000));
      sdk.callFunction(fixture.pair, &ERC20::approve, fixture.router, lp);
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      uint256_t recipientNativeBefore = sdk.getNativeBalance(recipient);
      uint256_t beneficiaryNativeBefore = sdk.getNativeBalance(beneficiary);
      uint256_t routerNativeBefore = sdk.getNativeBalance(fixture.router);
      uint256_t pairTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.pair
      );
      uint256_t pairWrappedBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.pair
      );

      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(
          fixture.router, &DEXV2Router02::removeLiquidityNative,
          fixture.token, lp, uint256_t(0), uint256_t(0), recipient, fixture.deadline
        );
      }, "SHORT_TRANSFER");

      // Nothing settled: LP, both legs, the forwarded value and the stored
      // reserves were rolled back together.
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner) == lp);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore);
      CHECK(sdk.getNativeBalance(recipient) == recipientNativeBefore);
      CHECK(sdk.getNativeBalance(beneficiary) == beneficiaryNativeBefore);
      CHECK(sdk.getNativeBalance(fixture.router) == routerNativeBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == pairTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == pairWrappedBefore);
      checkCheckedSettlementReserves(
        sdk, fixture.pair, uint256_t(10000), uint256_t(10000)
      );
    }

    SECTION("token-leg short delivery is rejected atomically") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testRemoveLiquidityNativeRecipientTokenLegAtomic"
      );
      Address mock = deployCheckedSettlementNoOpToken(sdk);
      Address wrapped = sdk.deployContract<NativeWrapper>(
        std::string("RecipientWrapped"), std::string("RWT"), uint8_t(18)
      );
      Address factory = sdk.deployContract<DEXV2Factory>(Address());
      Address router = sdk.deployContract<DEXV2Router02>(factory, wrapped);
      Address owner = sdk.getChainOwnerAccount().address;
      uint256_t deadline = checkedSettlementDeadline();
      sdk.callFunction(factory, &DEXV2Factory::createPair, mock, wrapped);
      Address pair = sdk.callViewFunction(
        factory, &DEXV2Factory::getPair, mock, wrapped
      );
      sdk.callFunction(wrapped, &NativeWrapper::deposit, uint256_t(2000));
      sdk.callFunction(wrapped, &ERC20::transfer, pair, uint256_t(2000));
      sdk.callFunction(pair, &DEXV2Pair::mint, owner);
      uint256_t lp = sdk.callViewFunction(pair, &ERC20::balanceOf, owner);
      CHECK(lp == uint256_t(1000));
      sdk.callFunction(pair, &ERC20::approve, router, lp);
      Address recipient = checkedSettlementRecipient();
      uint256_t recipientNativeBefore = sdk.getNativeBalance(recipient);
      uint256_t recipientTokenBefore = sdk.callViewFunction(
        mock, &ERC20::balanceOf, recipient
      );

      // The no-op token reports canonical success while moving nothing, so the
      // pair's measured transfer check rejects the underlying burn leg with
      // SHORT_TRANSFER before the router can pay the native leg.
      requireCheckedSettlementRejection([&]() {
        sdk.callFunction(
          router, &DEXV2Router02::removeLiquidityNative,
          mock, lp, uint256_t(0), uint256_t(0), recipient, deadline
        );
      }, "SHORT_TRANSFER");

      CHECK(sdk.callViewFunction(pair, &ERC20::balanceOf, owner) == lp);
      CHECK(sdk.callViewFunction(mock, &ERC20::balanceOf, recipient)
        == recipientTokenBefore);
      CHECK(sdk.getNativeBalance(recipient) == recipientNativeBefore);
      checkCheckedSettlementReserves(sdk, pair, uint256_t(2000), uint256_t(2000));
    }
  }

  TEST_CASE(
    "DEXV2 removeLiquidityNative honors an intermediary EVM caller",
    "[dexv2-remove-liquidity-native-recipient]"
    "[dexv2-remove-liquidity-native-recipient-intermediary]"
  ) {
    // The LP holder that approves the router and then withdraws
    // must also be exercised as a deployed EVM contract, not only as the EOA
    // that signs the outer transaction. A relay contract reads its call target
    // from the first 20 bytes of its calldata and forwards the remainder, so a
    // single relay instance can approve the router on the pair and then invoke
    // removeLiquidityNative with msg.sender == relay. Each section uses a
    // distinct `to` recipient so the payout routing is observed independently
    // of who the caller is.
    //
    // The EOA and value-retaining EVM recipients are positive controls that
    // hold in both the old and the current code. The forwarding EVM recipient is the
    // regression check: the old unchecked sendTokens accepts the
    // forwarding frame's success and commits a misdelivered withdrawal, while
    // the checked payout rejects it and rolls the whole withdrawal back.

    SECTION("intermediary EVM caller pays an EOA recipient") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testRemoveLiquidityNativeIntermediaryEoa"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "IntermediaryEoa", uint256_t(10000)
      );
      TestAccount chainOwner = sdk.getChainOwnerAccount();
      Address relay = sdk.deployBytecode(
        checkedSettlementInitCode(checkedSettlementRelayRuntime())
      );
      uint256_t lp = sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner);
      CHECK(lp == uint256_t(9000));
      // The relay becomes the LP holder and therefore the router's caller.
      sdk.callFunction(fixture.pair, &ERC20::transfer, relay, lp);
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, relay) == lp);
      // The relay approves the router itself, so the allowance owner is the
      // deployed contract rather than the EOA that signs the relay transaction.
      sdk.advanceChain({sdk.createNewTx(
        chainOwner, relay, uint256_t(0),
        checkedSettlementRelayInput(
          fixture.pair,
          checkedSettlementCalldata<Address, uint256_t>("approve", fixture.router, lp)
        )
      )});
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::allowance, relay, fixture.router)
        == lp);

      Address recipient = checkedSettlementRecipient();
      uint256_t relayTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, relay
      );
      uint256_t relayNativeBefore = sdk.getNativeBalance(relay);
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      uint256_t ownerNativeBefore = sdk.getNativeBalance(fixture.owner);
      uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      uint256_t recipientNativeBefore = sdk.getNativeBalance(recipient);
      uint256_t routerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.router
      );
      uint256_t routerWrappedBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.router
      );
      uint256_t routerNativeBefore = sdk.getNativeBalance(fixture.router);

      const auto results = sdk.advanceChainWithStatus({sdk.createNewTx(
        chainOwner, relay, uint256_t(0),
        checkedSettlementRelayInput(
          fixture.router,
          checkedSettlementCalldata<
            Address, uint256_t, uint256_t, uint256_t, Address, uint256_t
          >(
            "removeLiquidityNative", fixture.token, lp, uint256_t(0),
            uint256_t(0), recipient, fixture.deadline
          )
        )
      )});
      REQUIRE(results.size() == 1);
      CHECK(results.front().status
        == SDKTestSuite::AdvanceChainTxStatus::IncludedSucceeded);

      // Both measured legs land on the explicit `to`, exactly once.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore + uint256_t(9000));
      CHECK(sdk.getNativeBalance(recipient)
        == recipientNativeBefore + uint256_t(9000));
      // The intermediary caller spent only its LP and receives neither leg.
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, relay)
        == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, relay)
        == relayTokenBefore);
      CHECK(sdk.getNativeBalance(relay) == relayNativeBefore);
      // The EOA that signed the relay transaction is not paid either leg.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore);
      CHECK(sdk.getNativeBalance(fixture.owner) <= ownerNativeBefore); // gas aside
      // The router retains nothing of either leg.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.router)
        == routerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.router)
        == routerWrappedBefore);
      CHECK(sdk.getNativeBalance(fixture.router) == routerNativeBefore);
      // The pair keeps only the proportional remainder of both reserves.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(1000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(1000));
      CHECK(sdk.getNativeBalance(fixture.pair) == uint256_t(0));
      checkCheckedSettlementReserves(sdk, fixture.pair, uint256_t(1000), uint256_t(1000));
    }

    SECTION("intermediary EVM caller pays a retaining EVM recipient") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testRemoveLiquidityNativeIntermediaryEvmRetains"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "IntermediaryEvm", uint256_t(10000)
      );
      TestAccount chainOwner = sdk.getChainOwnerAccount();
      Address relay = sdk.deployBytecode(
        checkedSettlementInitCode(checkedSettlementRelayRuntime())
      );
      // The receive frame increments SLOAD(0) and reverts unless the counter is
      // one, so it succeeds exactly once and retains the transferred value.
      Address recipient = sdk.deployBytecode(checkedSettlementInitCode(Hex::toBytes(
        "0x6000546001018060005560011460155760006000fd5b00"
      )));
      uint256_t lp = sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner);
      CHECK(lp == uint256_t(9000));
      sdk.callFunction(fixture.pair, &ERC20::transfer, relay, lp);
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, relay) == lp);
      sdk.advanceChain({sdk.createNewTx(
        chainOwner, relay, uint256_t(0),
        checkedSettlementRelayInput(
          fixture.pair,
          checkedSettlementCalldata<Address, uint256_t>("approve", fixture.router, lp)
        )
      )});
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::allowance, relay, fixture.router)
        == lp);

      uint256_t relayTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, relay
      );
      uint256_t relayNativeBefore = sdk.getNativeBalance(relay);
      uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      uint256_t recipientNativeBefore = sdk.getNativeBalance(recipient);
      uint256_t routerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.router
      );
      uint256_t routerWrappedBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.router
      );
      uint256_t routerNativeBefore = sdk.getNativeBalance(fixture.router);

      const auto results = sdk.advanceChainWithStatus({sdk.createNewTx(
        chainOwner, relay, uint256_t(0),
        checkedSettlementRelayInput(
          fixture.router,
          checkedSettlementCalldata<
            Address, uint256_t, uint256_t, uint256_t, Address, uint256_t
          >(
            "removeLiquidityNative", fixture.token, lp, uint256_t(0),
            uint256_t(0), recipient, fixture.deadline
          )
        )
      )});
      REQUIRE(results.size() == 1);
      CHECK(results.front().status
        == SDKTestSuite::AdvanceChainTxStatus::IncludedSucceeded);

      // The EVM recipient is paid both legs exactly once and retains them.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore + uint256_t(9000));
      CHECK(sdk.getNativeBalance(recipient)
        == recipientNativeBefore + uint256_t(9000));
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, relay)
        == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, relay)
        == relayTokenBefore);
      CHECK(sdk.getNativeBalance(relay) == relayNativeBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.router)
        == routerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.router)
        == routerWrappedBefore);
      CHECK(sdk.getNativeBalance(fixture.router) == routerNativeBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(1000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(1000));
      checkCheckedSettlementReserves(sdk, fixture.pair, uint256_t(1000), uint256_t(1000));
    }

    SECTION("intermediary EVM caller forwarding recipient is rejected atomically") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testRemoveLiquidityNativeIntermediaryForwards"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "IntermediaryForward", uint256_t(10000)
      );
      TestAccount chainOwner = sdk.getChainOwnerAccount();
      Address relay = sdk.deployBytecode(
        checkedSettlementInitCode(checkedSettlementRelayRuntime())
      );
      // The receive frame forwards its entire call value to a fixed beneficiary
      // and then stops, so the intended recipient keeps nothing even though the
      // dispatched frame reports success.
      const Bytes forwardingRuntime{
        0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0x60, 0x00,
        0x34,
        0x73,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xbb,
        0x5a, 0xf1, 0x50, 0x00
      };
      Address recipient = sdk.deployBytecode(checkedSettlementInitCode(forwardingRuntime));
      Address beneficiary = Address(
        bytes::hex("0x00000000000000000000000000000000000000bb")
      );
      uint256_t lp = sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner);
      CHECK(lp == uint256_t(9000));
      sdk.callFunction(fixture.pair, &ERC20::transfer, relay, lp);
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, relay) == lp);
      sdk.advanceChain({sdk.createNewTx(
        chainOwner, relay, uint256_t(0),
        checkedSettlementRelayInput(
          fixture.pair,
          checkedSettlementCalldata<Address, uint256_t>("approve", fixture.router, lp)
        )
      )});
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::allowance, relay, fixture.router)
        == lp);

      uint256_t relayTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, relay
      );
      uint256_t relayNativeBefore = sdk.getNativeBalance(relay);
      uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      uint256_t recipientNativeBefore = sdk.getNativeBalance(recipient);
      uint256_t beneficiaryNativeBefore = sdk.getNativeBalance(beneficiary);
      uint256_t routerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.router
      );
      uint256_t routerWrappedBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.router
      );
      uint256_t routerNativeBefore = sdk.getNativeBalance(fixture.router);
      uint256_t pairTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.pair
      );
      uint256_t pairWrappedBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.pair
      );

      // Build the transaction directly instead of through createNewTx(): the
      // gas estimator executes the call and would surface the router's
      // rejection as a construction-time exception, before the block is
      // included. This test is about an included transaction
      // whose execution failed, so pin an explicit gas limit and let the block
      // record the failure.
      TxBlock relayTx(
        relay, chainOwner.address,
        checkedSettlementRelayInput(
          fixture.router,
          checkedSettlementCalldata<
            Address, uint256_t, uint256_t, uint256_t, Address, uint256_t
          >(
            "removeLiquidityNative", fixture.token, lp, uint256_t(0),
            uint256_t(0), recipient, fixture.deadline
          )
        ),
        sdk.getOptions().getChainID(),
        sdk.getState().getNativeNonce(chainOwner.address),
        uint256_t(0),
        uint256_t(1000000000),
        uint256_t(1000000000),
        uint256_t(9000000),
        chainOwner.privKey
      );
      const auto results = sdk.advanceChainWithStatus({relayTx});
      REQUIRE(results.size() == 1);
      // The relay reports the router's rejection instead of committing the
      // misdelivered withdrawal.
      CHECK(results.front().status
        == SDKTestSuite::AdvanceChainTxStatus::IncludedFailed);
      CHECK(results.front().code != 0);

      // Nothing settled: LP, both legs, the forwarded value and the stored
      // reserves were rolled back together.
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, relay) == lp);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, relay)
        == relayTokenBefore);
      CHECK(sdk.getNativeBalance(relay) == relayNativeBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore);
      CHECK(sdk.getNativeBalance(recipient) == recipientNativeBefore);
      CHECK(sdk.getNativeBalance(beneficiary) == beneficiaryNativeBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.router)
        == routerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.router)
        == routerWrappedBefore);
      CHECK(sdk.getNativeBalance(fixture.router) == routerNativeBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == pairTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == pairWrappedBefore);
      checkCheckedSettlementReserves(
        sdk, fixture.pair, uint256_t(10000), uint256_t(10000)
      );
    }
  }

  TEST_CASE(
    "DEXV2 native routes settle a per-call native value budget",
    "[dexv2-native-value-budget]"
  ) {
    SECTION("contract caller forwards an exact native budget without a refund") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetExactRelay"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetExactRelay", uint256_t(10000)
      );
      const TestAccount owner = sdk.getChainOwnerAccount();
      const Address relay = sdk.deployBytecode(
        checkedSettlementInitCode(checkedSettlementValueRelayRevertRuntime())
      );
      const Address recipient = checkedSettlementRecipient();
      const std::vector<Address> path = {fixture.wrapped, fixture.token};
      const uint256_t requiredIn =
        reserveOrderAmountIn(uint256_t(1000), uint256_t(10000), uint256_t(10000));
      REQUIRE(requiredIn == uint256_t(1115));
      const Bytes swapCallData = checkedSettlementCalldata<
        uint256_t, uint256_t, std::vector<Address>, Address, uint256_t
      >(
        "swapNativeForExactTokens", uint256_t(1000), requiredIn,
        path, recipient, fixture.deadline
      );
      const auto result = runPinnedTx(
        sdk, owner, relay, requiredIn,
        checkedSettlementRelayInput(fixture.router, swapCallData)
      );
      CHECK(result.status == SDKTestSuite::AdvanceChainTxStatus::IncludedSucceeded);
      CHECK(sdk.getNativeBalance(relay) == uint256_t(0));
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == uint256_t(1000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(11115));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(9000));
    }

    SECTION("addLiquidityNative refund callback failure aborts the call") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetAddLiquidityRefundCallback"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetAddRefund", uint256_t(10000)
      );
      const TestAccount owner = sdk.getChainOwnerAccount();
      const Address relay = sdk.deployBytecode(
        checkedSettlementInitCode(checkedSettlementValueRelayRevertRuntime())
      );
      // The relay pays the token leg, so fund it and let it approve the router.
      sdk.callFunction(fixture.token, &ERC20::transfer, relay, uint256_t(1000));
      const auto approve = runPinnedTx(
        sdk, owner, relay, uint256_t(0),
        checkedSettlementRelayInput(
          fixture.token,
          checkedSettlementCalldata<Address, uint256_t>(
            "approve", fixture.router, uint256_t(1000)
          )
        )
      );
      CHECK(approve.status == SDKTestSuite::AdvanceChainTxStatus::IncludedSucceeded);
      const uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      const uint256_t relayTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, relay
      );
      const uint256_t relayNativeBefore = sdk.getNativeBalance(relay);
      // 1:1 reserves make the 1000 token desired consume exactly 1000 native,
      // so the router owes the relay a 4000 refund. The relay's empty-calldata
      // receive frame reverts, so a checked refund must fail the whole call.
      const Bytes addCallData = checkedSettlementCalldata<
        Address, uint256_t, uint256_t, uint256_t, Address, uint256_t
      >(
        "addLiquidityNative", fixture.token, uint256_t(1000),
        uint256_t(0), uint256_t(0), relay, fixture.deadline
      );
      const auto result = runPinnedTx(
        sdk, owner, relay, uint256_t(5000),
        checkedSettlementRelayInput(fixture.router, addCallData)
      );
      CHECK(result.status == SDKTestSuite::AdvanceChainTxStatus::IncludedFailed);
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.getNativeBalance(relay) == relayNativeBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, relay)
        == relayTokenBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, relay)
        == uint256_t(0));
      checkCheckedSettlementReserves(
        sdk, fixture.pair, uint256_t(10000), uint256_t(10000)
      );
    }

    SECTION("swapNativeForExactTokens refund callback failure aborts the call") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetExactOutRefundCallback"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetExactOutRefund", uint256_t(10000)
      );
      const TestAccount owner = sdk.getChainOwnerAccount();
      const Address relay = sdk.deployBytecode(
        checkedSettlementInitCode(checkedSettlementValueRelayRevertRuntime())
      );
      const Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.wrapped, fixture.token};
      const uint256_t requiredIn =
        reserveOrderAmountIn(uint256_t(1000), uint256_t(10000), uint256_t(10000));
      CHECK(requiredIn == uint256_t(1115));
      const uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      const uint256_t relayNativeBefore = sdk.getNativeBalance(relay);
      // 10000 attached against a required 1115 leaves an 8885 refund owed to
      // the relay, whose receive frame reverts.
      const Bytes swapCallData = checkedSettlementCalldata<
        uint256_t, uint256_t, std::vector<Address>, Address, uint256_t
      >(
        "swapNativeForExactTokens", uint256_t(1000), uint256_t(10000),
        path, recipient, fixture.deadline
      );
      const auto result = runPinnedTx(
        sdk, owner, relay, uint256_t(10000),
        checkedSettlementRelayInput(fixture.router, swapCallData)
      );
      CHECK(result.status == SDKTestSuite::AdvanceChainTxStatus::IncludedFailed);
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.getNativeBalance(relay) == relayNativeBefore);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(10000));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(10000));
    }

    SECTION("token-to-native payouts require the recipient to be credited") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetPayoutCallback"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetPayout", uint256_t(10000)
      );
      const TestAccount owner = sdk.getChainOwnerAccount();
      const Address recipient = sdk.deployBytecode(
        checkedSettlementInitCode(checkedSettlementForwardingRecipientRuntime())
      );
      const Address beneficiary(
        bytes::hex("0x00000000000000000000000000000000000000bb")
      );
      const uint256_t beneficiaryNativeBefore = sdk.getNativeBalance(beneficiary);
      const uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      std::vector<Address> path = {fixture.token, fixture.wrapped};
      const Bytes exactInCallData = checkedSettlementCalldata<
        uint256_t, uint256_t, std::vector<Address>, Address, uint256_t
      >(
        "swapExactTokensForNative", uint256_t(1000), uint256_t(0),
        path, recipient, fixture.deadline
      );
      const auto exactIn = runPinnedTx(
        sdk, owner, fixture.router, uint256_t(0), exactInCallData
      );
      CHECK(exactIn.status == SDKTestSuite::AdvanceChainTxStatus::IncludedFailed);
      CHECK(sdk.getNativeBalance(beneficiary) == beneficiaryNativeBefore);
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(10000));
      const Bytes exactOutCallData = checkedSettlementCalldata<
        uint256_t, uint256_t, std::vector<Address>, Address, uint256_t
      >(
        "swapTokensForExactNative", uint256_t(1000), uint256_t(10000),
        path, recipient, fixture.deadline
      );
      const auto exactOut = runPinnedTx(
        sdk, owner, fixture.router, uint256_t(0), exactOutCallData
      );
      CHECK(exactOut.status == SDKTestSuite::AdvanceChainTxStatus::IncludedFailed);
      CHECK(sdk.getNativeBalance(beneficiary) == beneficiaryNativeBefore);
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(10000));
    }

    SECTION("refunded native value does not reappear after reload") {
      std::unique_ptr<Options> options;
      CheckedSettlementNativeFixture fixture;
      const Address recipient = checkedSettlementRecipient();
      {
        SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
          "testDEXV2NativeValueBudgetReload"
        );
        fixture = deployCheckedSettlementNativeFixture(
          sdk, "BudgetReload", uint256_t(10000)
        );
        std::vector<Address> path = {fixture.wrapped, fixture.token};
        sdk.callFunction(
          fixture.router, uint256_t(10000),
          &DEXV2Router02::swapNativeForExactTokens,
          uint256_t(1000), uint256_t(10000), path, recipient, fixture.deadline
        );
        CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
        options = std::make_unique<Options>(sdk.getOptions());
        sdk.saveSnapshot();
      }
      SDKTestSuite sdk(*options);
      // The overpayment was refunded inside the call, so the reloaded chain
      // must still show an empty router balance (the defect left 8885 behind).
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == uint256_t(1000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(11115));
      // The 1000-token exact output left the pair, so its token reserve is the
      // seeded 10000 minus that output. Asserting 10000 here would contradict
      // the swap itself and mask the reserve conservation being checked.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(9000));
    }

    SECTION("zero native value is rejected on every native-input route") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetZeroValue"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetZeroValue", uint256_t(10000)
      );
      const Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.wrapped, fixture.token};

      // Exact-output native route with no attached value: no budget, so it must
      // be rejected for insufficient native value rather than borrowing funds.
      requireCheckedSettlementRejection([&] {
        sdk.callFunction(
          fixture.router, uint256_t(0), &DEXV2Router02::swapNativeForExactTokens,
          uint256_t(1000), uint256_t(10000), path, recipient, fixture.deadline
        );
      }, "INSUFFICIENT_NATIVE_VALUE");
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(10000));

      // Positive controls: the other native-input routes reject a zero-value
      // call on their own library guard in both trees.
      requireCheckedSettlementRejection([&] {
        sdk.callFunction(
          fixture.router, uint256_t(0), &DEXV2Router02::swapExactNativeForTokens,
          uint256_t(0), path, recipient, fixture.deadline
        );
      }, "");
      requireCheckedSettlementRejection([&] {
        sdk.callFunction(
          fixture.router, uint256_t(0), &DEXV2Router02::addLiquidityNative,
          fixture.token, uint256_t(1000), uint256_t(0), uint256_t(0),
          recipient, fixture.deadline
        );
      }, "");

      // removeLiquidityNative is a native-output route: zero attached value is
      // the correct budget and the payout must settle to an EOA recipient.
      const uint256_t lp = sdk.callViewFunction(
        fixture.pair, &ERC20::balanceOf, fixture.owner
      );
      CHECK(lp == uint256_t(9000));
      sdk.callFunction(fixture.pair, &ERC20::approve, fixture.router, uint256_t(1000));
      const uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      const uint256_t recipientNativeBefore = sdk.getNativeBalance(recipient);
      sdk.callFunction(
        fixture.router, uint256_t(0), &DEXV2Router02::removeLiquidityNative,
        fixture.token, uint256_t(1000), uint256_t(0), uint256_t(0),
        recipient, fixture.deadline
      );
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore + uint256_t(1000));
      CHECK(sdk.getNativeBalance(recipient)
        == recipientNativeBefore + uint256_t(1000));
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner)
        == lp - uint256_t(1000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(9000));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair)
        == uint256_t(9000));
    }

    SECTION("a prefunded router cannot spend value it was not sent") {
      TestAccount second = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetPrefundedFollowup", {second}
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetPrefundFollowup", uint256_t(10000)
      );
      const uint256_t prefund(8885);
      // The router has no receive/fallback, so a plain transfer cannot fund it;
      // write the balance directly to model value left by an earlier caller.
      sdk.getState().setBalance(fixture.router, prefund);
      CHECK(sdk.getNativeBalance(fixture.router) == prefund);
      const Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.wrapped, fixture.token};
      const uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      // A second caller attaches no native value. It must not consume the
      // router's prefunded balance, so the call is rejected and the prefund
      // stays put.
      const Bytes swapCallData = checkedSettlementCalldata<
        uint256_t, uint256_t, std::vector<Address>, Address, uint256_t
      >(
        "swapNativeForExactTokens", uint256_t(1000), uint256_t(10000),
        path, recipient, fixture.deadline
      );
      const auto result = runPinnedTx(
        sdk, second, fixture.router, uint256_t(0), swapCallData
      );
      CHECK(result.status == SDKTestSuite::AdvanceChainTxStatus::IncludedFailed);
      CHECK(sdk.getNativeBalance(fixture.router) == prefund);
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(10000));
    }

    SECTION("swapNativeForExactTokens refunds overpayment in the same call") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetExactOutOverpay"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetExactOut", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.wrapped, fixture.token};
      const uint256_t exactOut(1000);
      // Independent integer oracle for the required input (same constant-product
      // fee formula written here, not read from the library under test).
      const uint256_t requiredIn =
        reserveOrderAmountIn(exactOut, uint256_t(10000), uint256_t(10000));
      CHECK(requiredIn == uint256_t(1115));
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      const uint256_t callerBefore = sdk.getNativeBalance(fixture.owner);
      const uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      const uint256_t wrappedPairBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.pair
      );
      // Overpay the exact-output route: the attached value exceeds the required
      // input, so the surplus must be returned by this same call.
      const Hash overpayTx = sdk.callFunction(
        fixture.router, uint256_t(10000), &DEXV2Router02::swapNativeForExactTokens,
        exactOut, uint256_t(10000), path, recipient, fixture.deadline
      );
      auto txInfo = sdk.getTx(overpayTx);
      auto tx = *txInfo.txBlockPtr;
      auto txExtra = sdk.getStorage().getTxAdditionalData(overpayTx);
      const uint256_t gasCost = txExtra->gasUsed * tx.getMaxFeePerGas();

      // The exact output is delivered and the pair's wrapped reserve grows by
      // exactly the required input, no more.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore + exactOut);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == wrappedPairBefore + requiredIn);
      // No unexplained value is retained by the router, and the caller is
      // debited exactly the required input plus gas (the excess was refunded).
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.getNativeBalance(fixture.owner)
        == callerBefore - gasCost - requiredIn);
    }

    SECTION("swapNativeForExactTokens accepts exactly the required value") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetExactOutEqual"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetExactOutEqual", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.wrapped, fixture.token};
      const uint256_t exactOut(1000);
      const uint256_t requiredIn =
        reserveOrderAmountIn(exactOut, uint256_t(10000), uint256_t(10000));
      CHECK(requiredIn == uint256_t(1115));
      const uint256_t callerBefore = sdk.getNativeBalance(fixture.owner);
      const uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      const uint256_t wrappedPairBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.pair
      );
      // Attach exactly the required input. The whole budget is spent by this
      // call, no refund is due, and the router retains nothing.
      const Hash exactTx = sdk.callFunction(
        fixture.router, requiredIn, &DEXV2Router02::swapNativeForExactTokens,
        exactOut, uint256_t(10000), path, recipient, fixture.deadline
      );
      auto txInfo = sdk.getTx(exactTx);
      auto tx = *txInfo.txBlockPtr;
      auto txExtra = sdk.getStorage().getTxAdditionalData(exactTx);
      const uint256_t gasCost = txExtra->gasUsed * tx.getMaxFeePerGas();

      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore + exactOut);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == wrappedPairBefore + requiredIn);
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.getNativeBalance(fixture.owner)
        == callerBefore - gasCost - requiredIn);
    }

    SECTION("swapNativeForExactTokens rejects one wei below the required value") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetExactOutUnderpay"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetExactOutUnderpay", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.wrapped, fixture.token};
      const uint256_t exactOut(1000);
      const uint256_t requiredIn =
        reserveOrderAmountIn(exactOut, uint256_t(10000), uint256_t(10000));
      CHECK(requiredIn == uint256_t(1115));
      const uint256_t recipientTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      const uint256_t wrappedPairBefore = sdk.callViewFunction(
        fixture.wrapped, &ERC20::balanceOf, fixture.pair
      );
      // One wei short of the required input: the route must reject instead of
      // topping the budget up from any other balance, and the rejected call
      // must leave no state (including the attached value) behind.
      bool rejected = false;
      std::string message;
      try {
        sdk.callFunction(
          fixture.router, requiredIn - uint256_t(1),
          &DEXV2Router02::swapNativeForExactTokens,
          exactOut, uint256_t(10000), path, recipient, fixture.deadline
        );
      } catch (const std::exception& error) {
        rejected = true;
        message = error.what();
      }
      CAPTURE(message);
      CHECK(rejected);
      CHECK(message.find("INSUFFICIENT_NATIVE_VALUE") != std::string::npos);
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientTokenBefore);
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == wrappedPairBefore);
    }

    SECTION("a later call cannot spend native left by an earlier caller") {
      TestAccount second = TestAccount::newRandomAccount();
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetPrefunded", {second}
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetPrefunded", uint256_t(10000)
      );
      std::vector<Address> path = {fixture.wrapped, fixture.token};
      // First caller overpays. On the fixed router the surplus is refunded
      // immediately, so no value remains in the router afterwards.
      sdk.callFunction(
        fixture.router, uint256_t(10000), &DEXV2Router02::swapNativeForExactTokens,
        uint256_t(1000), uint256_t(10000), path, checkedSettlementRecipient(),
        fixture.deadline
      );
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));

      Address recipient = Address(
        bytes::hex("0x00000000000000000000000000000000000000bb")
      );
      const uint256_t recipientBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      const auto reservesBefore = sdk.callViewFunction(
        fixture.pair, &DEXV2Pair::getReserves
      );
      // The second caller attaches no native value at all. It must be rejected
      // for insufficient budget even though the first caller's value would have
      // covered the input before the fix (the router balance would have held
      // it). The same call also proves the failed route leaves no partial state.
      bool rejected = false;
      std::string message;
      try {
        sdk.callFunction(
          fixture.router, uint256_t(0), second, uint64_t(0),
          &DEXV2Router02::swapNativeForExactTokens,
          uint256_t(1000), uint256_t(10000), path, recipient, fixture.deadline
        );
      } catch (const std::exception& error) {
        rejected = true;
        message = error.what();
      }
      CAPTURE(message);
      CHECK(rejected);
      CHECK(message.find("INSUFFICIENT_NATIVE_VALUE") != std::string::npos);
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        == recipientBefore);
      const auto reservesAfter = sdk.callViewFunction(
        fixture.pair, &DEXV2Pair::getReserves
      );
      CHECK(std::get<0>(reservesAfter) == std::get<0>(reservesBefore));
      CHECK(std::get<1>(reservesAfter) == std::get<1>(reservesBefore));
    }

    SECTION("token-to-native routes reject attached native value") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetInbound"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetInbound", uint256_t(10000)
      );
      std::vector<Address> path = {fixture.token, fixture.wrapped};
      const uint256_t lp = sdk.callViewFunction(
        fixture.pair, &ERC20::balanceOf, fixture.owner
      );
      CHECK(lp == uint256_t(9000));
      sdk.callFunction(fixture.pair, &ERC20::approve, fixture.router, lp);
      Address recipient = checkedSettlementRecipient();

      // Exact-input token->native: native value is not an input for this route,
      // so any attached value must be rejected rather than kept by the router.
      requireCheckedSettlementRejection([&] {
        sdk.callFunction(
          fixture.router, uint256_t(5000), &DEXV2Router02::swapExactTokensForNative,
          uint256_t(1000), uint256_t(0), path, recipient, fixture.deadline
        );
      }, "DEXV2Router02::swapExactTokensForNative: UNEXPECTED_NATIVE_VALUE");
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));

      // Exact-output token->native: same rejection.
      requireCheckedSettlementRejection([&] {
        sdk.callFunction(
          fixture.router, uint256_t(5000), &DEXV2Router02::swapTokensForExactNative,
          uint256_t(1000), uint256_t(10000), path, recipient, fixture.deadline
        );
      }, "DEXV2Router02::swapTokensForExactNative: UNEXPECTED_NATIVE_VALUE");
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));

      // removeLiquidityNative only returns the native leg; attached value is
      // rejected and the LP position is untouched.
      requireCheckedSettlementRejection([&] {
        sdk.callFunction(
          fixture.router, uint256_t(5000), &DEXV2Router02::removeLiquidityNative,
          fixture.token, lp, uint256_t(0), uint256_t(0), recipient,
          fixture.deadline
        );
      }, "DEXV2Router02::removeLiquidityNative: UNEXPECTED_NATIVE_VALUE");
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, fixture.owner)
        == lp);
      checkCheckedSettlementReserves(
        sdk, fixture.pair, uint256_t(10000), uint256_t(10000)
      );
    }

    SECTION("included native-output guards preserve every value ledger") {
      const std::vector<std::string> routes{
        "removeLiquidityNative", "swapExactTokensForNative", "swapTokensForExactNative"
      };
      for (size_t route = 0; route < routes.size(); ++route) {
        DYNAMIC_SECTION(routes[route]) {
          SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
            "testDEXV2NativeValueBudgetIncluded" + std::to_string(route)
          );
          CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
            sdk, "BudgetIncluded" + std::to_string(route), uint256_t(10000)
          );
          const TestAccount owner = sdk.getChainOwnerAccount();
          const Address recipient = checkedSettlementRecipient();
          const uint256_t prefund(8885);
          sdk.getState().setBalance(fixture.router, prefund);
          sdk.callFunction(fixture.pair, &ERC20::approve, fixture.router, uint256_t(9000));
          const std::vector<Address> path{fixture.token, fixture.wrapped};
          const Bytes callData = route == 0
            ? checkedSettlementCalldata<
                Address, uint256_t, uint256_t, uint256_t, Address, uint256_t
              >(
                routes[route], fixture.token, uint256_t(1000), uint256_t(0),
                uint256_t(0), recipient, fixture.deadline
              )
            : checkedSettlementCalldata<
                uint256_t, uint256_t, std::vector<Address>, Address, uint256_t
              >(
                routes[route], uint256_t(1000),
                route == 1 ? uint256_t(0) : uint256_t(10000),
                path, recipient, fixture.deadline
              );

          // Hand-derived controls from 10000/10000 reserves: burning 1000 LP
          // pays 1000 of each leg; exact 1000 token input pays
          // floor(9970000000 / 10997000) = 906 native; exact
          // 1000 native output costs floor(10000000000 / 8973000) + 1 = 1115
          // tokens. The same calldata must execute successfully with value 0
          // before it can serve as an unexpected-value rejection oracle.
          const uint256_t tokenSpent = route == 0 ? uint256_t(0)
            : route == 1 ? uint256_t(1000) : uint256_t(1115);
          const uint256_t nativePaid = route == 1 ? uint256_t(906) : uint256_t(1000);
          const uint256_t tokenPaid = route == 0 ? uint256_t(1000) : uint256_t(0);
          const auto control = runPinnedTx(sdk, owner, fixture.router, uint256_t(0), callData);
          REQUIRE(control.status == SDKTestSuite::AdvanceChainTxStatus::IncludedSucceeded);
          CHECK(control.code == 0);
          CHECK_FALSE(sdk.getEvents(control.hash).empty());
          CHECK(sdk.getNativeBalance(fixture.router) == prefund);
          CHECK(sdk.getNativeBalance(recipient) == nativePaid);
          CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient) == tokenPaid);
          CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, owner.address)
            == uint256_t(990000) - tokenSpent);
          CHECK(sdk.callViewFunction(fixture.token, &ERC20::allowance, owner.address, fixture.router)
            == uint256_t(990000) - tokenSpent);
          CHECK(sdk.callViewFunction(fixture.pair, &ERC20::balanceOf, owner.address)
            == (route == 0 ? uint256_t(8000) : uint256_t(9000)));
          CHECK(sdk.callViewFunction(fixture.pair, &ERC20::allowance, owner.address, fixture.router)
            == (route == 0 ? uint256_t(8000) : uint256_t(9000)));
          CHECK(sdk.callViewFunction(fixture.pair, &ERC20::totalSupply)
            == (route == 0 ? uint256_t(9000) : uint256_t(10000)));
          CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::totalSupply)
            == uint256_t(10000) - nativePaid);
          CHECK(sdk.getNativeBalance(fixture.wrapped) == uint256_t(10000) - nativePaid);
          const uint256_t pairToken = uint256_t(10000) + tokenSpent - tokenPaid;
          const uint256_t pairWrapped = uint256_t(10000) - nativePaid;
          CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.pair) == pairToken);
          CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair) == pairWrapped);
          const bool tokenFirst = sdk.callViewFunction(fixture.pair, &DEXV2Pair::token0) == fixture.token;
          checkCheckedSettlementReserves(
            sdk, fixture.pair, tokenFirst ? pairToken : pairWrapped,
            tokenFirst ? pairWrapped : pairToken
          );

          // Snapshot caller/recipient/router/pair/wrapper native balances,
          // every token and LP balance at those addresses, all three supplies,
          // caller allowances, and the complete reserves tuple. Only the
          // signer's outer fee and nonce may change on an included failure.
          const std::vector<Address> accounts{
            owner.address, recipient, fixture.router, fixture.pair, fixture.wrapped
          };
          const std::vector<Address> assets{fixture.token, fixture.wrapped, fixture.pair};
          auto nativeLedger = [&]() {
            std::vector<uint256_t> ledger;
            for (const auto& account : accounts) ledger.push_back(sdk.getNativeBalance(account));
            return ledger;
          };
          auto tokenLedger = [&]() {
            std::vector<uint256_t> ledger;
            for (const auto& asset : assets) {
              ledger.push_back(sdk.callViewFunction(asset, &ERC20::totalSupply));
              ledger.push_back(sdk.callViewFunction(
                asset, &ERC20::allowance, owner.address, fixture.router
              ));
              for (const auto& account : accounts) {
                ledger.push_back(sdk.callViewFunction(asset, &ERC20::balanceOf, account));
              }
            }
            return ledger;
          };
          for (const uint256_t attached : {uint256_t(1), uint256_t(5000)}) {
            CAPTURE(routes[route], attached);
            auto expectedNative = nativeLedger();
            const auto expectedTokens = tokenLedger();
            const auto expectedReserves = sdk.callViewFunction(fixture.pair, &DEXV2Pair::getReserves);
            const uint64_t nonceBefore = sdk.getNativeNonce(owner.address);
            const auto result = runPinnedTx(sdk, owner, fixture.router, attached, callData);
            REQUIRE(result.status != SDKTestSuite::AdvanceChainTxStatus::NotIncluded);
            CHECK(result.status == SDKTestSuite::AdvanceChainTxStatus::IncludedFailed);
            CHECK(result.code != 0);
            REQUIRE(result.gasUsed > 0);
            const auto txData = sdk.getStorage().getTxAdditionalData(result.hash);
            REQUIRE(txData.has_value());
            CHECK_FALSE(txData->succeeded);
            CHECK(txData->gasUsed == static_cast<uint64_t>(result.gasUsed));
            // runPinnedTx pins maxFeePerGas == maxPriorityFeePerGas == 1e9;
            // BDK burns gasUsed * fixed price even when execution fails.
            const uint256_t fee = uint256_t(result.gasUsed) * uint256_t(1000000000);
            expectedNative.front() -= fee;
            CHECK(nativeLedger() == expectedNative);
            CHECK(sdk.getNativeNonce(owner.address) == nonceBefore + 1);
            CHECK(tokenLedger() == expectedTokens);
            const auto reserves = sdk.callViewFunction(fixture.pair, &DEXV2Pair::getReserves);
            CHECK(std::get<0>(reserves) == std::get<0>(expectedReserves));
            CHECK(std::get<1>(reserves) == std::get<1>(expectedReserves));
            CHECK(std::get<2>(reserves) == std::get<2>(expectedReserves));
            CHECK(sdk.getEvents(result.hash).empty());
          }
        }
      }
    }

    SECTION("swapExactNativeForTokens spends exactly the attached value") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetExactIn"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetExactIn", uint256_t(10000)
      );
      Address recipient = checkedSettlementRecipient();
      std::vector<Address> path = {fixture.wrapped, fixture.token};
      const uint256_t tokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, recipient
      );
      sdk.callFunction(
        fixture.router, uint256_t(1000), &DEXV2Router02::swapExactNativeForTokens,
        uint256_t(0), path, recipient, fixture.deadline
      );
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, recipient)
        > tokenBefore);
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(11000));
    }

    SECTION("addLiquidityNative refunds unspent native value") {
      SDKTestSuite sdk = SDKTestSuite::createNewEnvironment(
        "testDEXV2NativeValueBudgetAddLiquidity"
      );
      CheckedSettlementNativeFixture fixture = deployCheckedSettlementNativeFixture(
        sdk, "BudgetAddLiquidity", uint256_t(10000)
      );
      const uint256_t ownerTokenBefore = sdk.callViewFunction(
        fixture.token, &ERC20::balanceOf, fixture.owner
      );
      const uint256_t callerBefore = sdk.getNativeBalance(fixture.owner);
      const Hash addTx = sdk.callFunction(
        fixture.router, uint256_t(5000), &DEXV2Router02::addLiquidityNative,
        fixture.token, uint256_t(1000), uint256_t(0), uint256_t(0),
        fixture.owner, fixture.deadline
      );
      auto txInfo = sdk.getTx(addTx);
      auto tx = *txInfo.txBlockPtr;
      auto txExtra = sdk.getStorage().getTxAdditionalData(addTx);
      const uint256_t gasCost = txExtra->gasUsed * tx.getMaxFeePerGas();
      // 1:1 reserves mean the 1000 token desired consumes exactly 1000 native,
      // so the remaining 4000 of attached value is returned in the same call.
      CHECK(sdk.callViewFunction(fixture.token, &ERC20::balanceOf, fixture.owner)
        == ownerTokenBefore - uint256_t(1000));
      CHECK(sdk.callViewFunction(fixture.wrapped, &ERC20::balanceOf, fixture.pair)
        == uint256_t(11000));
      CHECK(sdk.getNativeBalance(fixture.router) == uint256_t(0));
      CHECK(sdk.getNativeBalance(fixture.owner)
        == callerBefore - gasCost - uint256_t(1000));
    }
  }
}

