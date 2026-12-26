/*
Copyright (c) [2023-2024] [AppLayer Developers]

This software is distributed under the MIT License.
See the LICENSE.txt file in the project root for more information.
*/

#ifndef ECDSA_H
#define ECDSA_H

#include <secp256k1_recovery.h> // includes secp256k1.h

#include "utils.h"

using PrivKey = Hash;
using PubKey = FixedBytes<33>;
using UPubKey = FixedBytes<65>;

/// Namespace for abstracting secp256k1 functions.
namespace Secp256k1 {
  /// secp256k1_context pointer deleter for RAII.
  struct ContextDeleter {
    /**
     * Call operator.
     * @param ctx The context pointer to delete.
     */
    void operator()(secp256k1_context* ctx) const { secp256k1_context_destroy(ctx); }
  };

  /// secp256k1_context pointer wrapper/getter for RAII.
  const secp256k1_context* getCtx();

  /**
   * Elliptic curve constant (2^256 - 2^32 - 2^9 - 2^8 - 2^7 - 2^6 - 2^4 - 1).
   * Equals to `0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141`.
   */
  static const uint256_t ecConst(
    "115792089237316195423570985008687907852837564279074904382605163141518161494337"
  );

  /**
   * Recover a public key from a signature and its hash.
   * @param sig The signature to use for recovery.
   * @param msg The message hash to use for recovery.
   * @return The recovered uncompressed public key, or an empty string on failure.
   */
  UPubKey recover(const Signature& sig, const Hash& msg);

  /**
   * Create an [ECDSA](https://en.wikipedia.org/wiki/Elliptic_Curve_Digital_Signature_Algorithm) signature.
   * @param r The first half (32 bytes) of the ECDSA signature.
   * @param s The second half (32 bytes) of the ECDSA signature.
   * @param v The recovery id (1 byte).
   * @return The full ECDSA signature.
   */
  Signature makeSig(const uint256_t& r, const uint256_t& s, const uint8_t& v);

  /**
   * Check if an ECDSA signature is a canonical (EIP-2) transaction signature.
   * Requires `v` in {0, 1}, `0 < r < n` and `0 < s <= n/2`, where `n` is
   * `Secp256k1::ecConst`. High-S signatures are rejected: they are malleable
   * encodings of an equivalent low-S signature. This is used only by the
   * TxBlock constructors; `recover` (and therefore ECRECOVER) still accepts
   * high-S signatures, as required by EIP-2.
   * @param r The first half (32 bytes) of the ECDSA signature.
   * @param s The second half (32 bytes) of the ECDSA signature.
   * @param v The recovery ID (1 byte).
   * @return `true` if the signature is a valid canonical transaction signature.
   */
  bool verifySig(const uint256_t& r, const uint256_t& s, const uint8_t& v);

  /**
   * Derive an uncompressed public key from a private one.
   * @param key The private key to derive from.
   * @return The derived uncompressed public key.
   */
  UPubKey toUPub(const PrivKey& key);

  /**
   * Derive an uncompressed public key from a compressed public one.
   * @param key The compressed public key to derive from.
   * @return The derived uncompressed public key.
   */
  UPubKey toUPub(const PubKey& key);

  /**
   * Derive a compressed public key from a private one.
   * @param key The private key to derive from.
   * @return The derived compressed public key.
   */
  PubKey toPub(const PrivKey& key);

  /**
   * Derive an address from a given uncompressed public key.
   * @param key The uncompressed public key to derive from.
   * @return The derived address.
   */
  Address toAddress(const UPubKey& key);

  /**
   * Derive an address from a given compressed public key.
   * @param key The compressed public key to derive from.
   * @return The derived address.
   */
  Address toAddress(const PubKey& key);

  /**
   * Sign a message hash using a given private key.
   * @param msg The message hash to sign.
   * @param key The private key to use for signing.
   * @return The signature of the message hash.
   */
  Signature sign(const Hash& msg, const PrivKey& key);

  /**
   * Verify a signature against a given public key and message hash.
   * @param msg The message hash to use for verification.
   * @param key The uncompressed public key to use for verification.
   * @param sig The signature to verify.
   * @return `true` if the signature is verified, `false` otherwise.
   */
  bool verify(const Hash& msg, const UPubKey& key, const Signature& sig);
};

#endif  // ECDSA_H
