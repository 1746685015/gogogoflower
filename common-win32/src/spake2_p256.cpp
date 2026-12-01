/*
 * File: spake2_p256.cpp
 * Purpose: Implement constant-time NIST P-256 arithmetic and RFC 9382 SPAKE2 blinding.
 * SPDX-License-Identifier: MIT
 */

#include "remote/spake2_p256.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "remote/hkdf_sha256.h"

namespace
{

using LimbArray = std::array<std::uint32_t, 8>;

// NIST P-256 prime p = 2^256 - 2^224 + 2^192 + 2^96 - 1 (little-endian 32-bit limbs).
constexpr LimbArray P256_P = {
	0xffffffffU, 0xffffffffU, 0xffffffffU, 0x00000000U,
	0x00000000U, 0x00000000U, 0x00000001U, 0xffffffffU
};

// p - 2 for Fermat inversion.
constexpr LimbArray P256_P_MINUS_2 = {
	0xfffffffdU, 0xffffffffU, 0xffffffffU, 0x00000000U,
	0x00000000U, 0x00000000U, 0x00000001U, 0xffffffffU
};

// (p + 1) / 4 for square root mod p (p == 3 mod 4).
constexpr LimbArray P256_SQRT_EXP = {
	0x00000000U, 0x00000000U, 0x40000000U, 0x00000000U,
	0x00000000U, 0x40000000U, 0xc0000000U, 0x3fffffffU
};

// Group order n and n - 1.
constexpr LimbArray P256_N = {
	0xfc632551U, 0xf3b9cac2U, 0xa7179e84U, 0xbce6faadU,
	0xffffffffU, 0xffffffffU, 0x00000000U, 0xffffffffU
};

constexpr LimbArray P256_N_MINUS_1 = {
	0xfc632550U, 0xf3b9cac2U, 0xa7179e84U, 0xbce6faadU,
	0xffffffffU, 0xffffffffU, 0x00000000U, 0xffffffffU
};

// Curve parameter b in y^2 = x^3 - 3x + b (mod p).
constexpr LimbArray P256_B = {
	0x27d2604bU, 0x3bce3c3eU, 0xcc53b0f6U, 0x651d06b0U,
	0x769886bcU, 0xb3ebbd55U, 0xaa3a93e7U, 0x5ac635d8U
};

// Base point G coordinates (standard affine).
constexpr LimbArray P256_GX = {
	0xd898c296U, 0xf4a13945U, 0x2deb33a0U, 0x77037d81U,
	0x63a440f2U, 0xf8bce6e5U, 0xe12c4247U, 0x6b17d1f2U
};

constexpr LimbArray P256_GY = {
	0x37bf51f5U, 0xcbb64068U, 0x6b315eceU, 0x2bce3357U,
	0x7c0f9e16U, 0x8ee7eb4aU, 0xfe1a7f9bU, 0x4fe342e2U
};

// RFC 9382 Section 4 compressed SEC1 encodings for P-256 generators M and N.
constexpr std::array<std::uint8_t, 33> RFC9382_M_COMPRESSED = {
	0x02U,
	0x88U, 0x6eU, 0x2fU, 0x97U, 0xacU, 0xe4U, 0x6eU, 0x55U,
	0xbaU, 0x9dU, 0xd7U, 0x24U, 0x25U, 0x79U, 0xf2U, 0x99U,
	0x3bU, 0x64U, 0xe1U, 0x6eU, 0xf3U, 0xdcU, 0xabU, 0x95U,
	0xafU, 0xd4U, 0x97U, 0x33U, 0x3dU, 0x8fU, 0xa1U, 0x2fU
};

constexpr std::array<std::uint8_t, 33> RFC9382_N_COMPRESSED = {
	0x03U,
	0xd8U, 0xbbU, 0xd6U, 0xc6U, 0x39U, 0xc6U, 0x29U, 0x37U,
	0xb0U, 0x4dU, 0x99U, 0x7fU, 0x38U, 0xc3U, 0x77U, 0x07U,
	0x19U, 0xc6U, 0x29U, 0xd7U, 0x01U, 0x4dU, 0x49U, 0xa2U,
	0x4bU, 0x4fU, 0x98U, 0xbaU, 0xa1U, 0x29U, 0x2bU, 0x49U
};

constexpr std::array<std::uint8_t, 19> SPAKE2_W_HKDF_INFO = {
	'r', 'd', 's', '-', 's', 'p', 'a', 'k', 'e', '2', '-', 'p', '2', '5', '6', '-', 'w', '-', 'v'
};

// R = 2^256 mod p = 2^256 - p.
constexpr LimbArray P256_R_MOD_P = {
	0x00000001U, 0x00000000U, 0x00000000U, 0xffffffffU,
	0xffffffffU, 0xffffffffU, 0xfffffffeU, 0x00000000U
};

std::uint32_t IsNonZeroU32(std::uint32_t value)
{
	return (value | (0U - value)) >> 31U;
}

std::uint32_t MaskFromBit(std::uint32_t bit)
{
	return static_cast<std::uint32_t>(0U - (bit & 1U));
}

void AppendUint64Le(std::uint64_t value, std::vector<std::uint8_t> *output)
{
	for (std::size_t index = 0; index < sizeof(value); ++index)
		output->push_back(static_cast<std::uint8_t>((value >> (index * 8U)) & 0xffU));
}

void AppendLengthPrefixed(
	const std::uint8_t *data,
	std::size_t length,
	std::vector<std::uint8_t> *output)
{
	AppendUint64Le(static_cast<std::uint64_t>(length), output);
	if (data != nullptr && length != 0)
		output->insert(output->end(), data, data + length);
}

LimbArray SelectLimbs(const LimbArray &whenZero, const LimbArray &whenOne, std::uint32_t bit)
{
	const std::uint32_t mask = MaskFromBit(bit);
	LimbArray output{};
	for (std::size_t index = 0; index < 8U; ++index)
		output[index] = (whenZero[index] & ~mask) | (whenOne[index] & mask);
	return output;
}

bool LimbsIsZero(const LimbArray &value)
{
	std::uint32_t acc = 0;
	for (std::uint32_t limb : value)
		acc |= limb;
	return acc == 0;
}

bool LimbsEqual(const LimbArray &left, const LimbArray &right)
{
	std::uint32_t diff = 0;
	for (std::size_t index = 0; index < 8U; ++index)
		diff |= left[index] ^ right[index];
	return diff == 0;
}

std::uint32_t AddRaw(const LimbArray &a, const LimbArray &b, LimbArray *out)
{
	std::uint64_t carry = 0;
	for (std::size_t index = 0; index < 8U; ++index)
	{
		const std::uint64_t sum = static_cast<std::uint64_t>(a[index]) + b[index] + carry;
		(*out)[index] = static_cast<std::uint32_t>(sum);
		carry = sum >> 32U;
	}
	return static_cast<std::uint32_t>(carry);
}

std::uint32_t SubRaw(const LimbArray &a, const LimbArray &b, LimbArray *out)
{
	std::uint64_t borrow = 0;
	for (std::size_t index = 0; index < 8U; ++index)
	{
		const std::uint64_t lhs = a[index];
		const std::uint64_t rhs = static_cast<std::uint64_t>(b[index]) + borrow;
		const std::uint64_t diff = lhs - rhs;
		(*out)[index] = static_cast<std::uint32_t>(diff);
		// Constant-time borrow extraction: lhs <= 2^32-1 and rhs <= 2^32, so bit 63 is 1 iff lhs < rhs.
		borrow = (diff >> 63U) & 1ULL;
	}
	return static_cast<std::uint32_t>(borrow);
}

bool LimbsLessThan(const LimbArray &a, const LimbArray &b)
{
	LimbArray ignored{};
	return SubRaw(a, b, &ignored) != 0;
}

LimbArray FeAdd(const LimbArray &a, const LimbArray &b)
{
	LimbArray sum{};
	const std::uint32_t carry = AddRaw(a, b, &sum);
	LimbArray reduced{};
	const std::uint32_t borrow = SubRaw(sum, P256_P, &reduced);
	const std::uint32_t useReduced = carry | (borrow ^ 1U);
	return SelectLimbs(sum, reduced, useReduced);
}

LimbArray FeSub(const LimbArray &a, const LimbArray &b)
{
	LimbArray diff{};
	const std::uint32_t borrow = SubRaw(a, b, &diff);
	LimbArray wrapped{};
	AddRaw(diff, P256_P, &wrapped);
	return SelectLimbs(diff, wrapped, borrow);
}

LimbArray FeNeg(const LimbArray &a)
{
	LimbArray zero{};
	return FeSub(zero, a);
}

// CIOS Montgomery multiplication mod P256_P. Because P256_P[0] == 0xffffffff, -P[0]^{-1} mod 2^32 == 1.
LimbArray FeMontMul(const LimbArray &a, const LimbArray &b)
{
	std::array<std::uint32_t, 10> t{};
	for (std::size_t i = 0; i < 8U; ++i)
	{
		std::uint64_t carry = 0;
		for (std::size_t j = 0; j < 8U; ++j)
		{
			const std::uint64_t product = static_cast<std::uint64_t>(t[j])
				+ static_cast<std::uint64_t>(a[i]) * static_cast<std::uint64_t>(b[j]) + carry;
			t[j] = static_cast<std::uint32_t>(product);
			carry = product >> 32U;
		}
		std::uint64_t top = static_cast<std::uint64_t>(t[8]) + carry;
		t[8] = static_cast<std::uint32_t>(top);
		t[9] = static_cast<std::uint32_t>(top >> 32U);

		const std::uint32_t m = t[0];
		carry = (static_cast<std::uint64_t>(t[0])
			+ static_cast<std::uint64_t>(m) * static_cast<std::uint64_t>(P256_P[0])) >> 32U;
		for (std::size_t j = 1; j < 8U; ++j)
		{
			const std::uint64_t product = static_cast<std::uint64_t>(t[j])
				+ static_cast<std::uint64_t>(m) * static_cast<std::uint64_t>(P256_P[j]) + carry;
			t[j - 1] = static_cast<std::uint32_t>(product);
			carry = product >> 32U;
		}
		top = static_cast<std::uint64_t>(t[8]) + carry;
		t[7] = static_cast<std::uint32_t>(top);
		t[8] = static_cast<std::uint32_t>(static_cast<std::uint64_t>(t[9]) + (top >> 32U));
		t[9] = 0;
	}

	LimbArray candidate{};
	for (std::size_t index = 0; index < 8U; ++index)
		candidate[index] = t[index];
	LimbArray reduced{};
	const std::uint32_t borrow = SubRaw(candidate, P256_P, &reduced);
	const std::uint32_t useReduced = IsNonZeroU32(t[8]) | (borrow ^ 1U);
	return SelectLimbs(candidate, reduced, useReduced);
}

const LimbArray &MontR2()
{
	static const LimbArray value = []() {
		LimbArray current = P256_R_MOD_P;
		for (int bit = 0; bit < 256; ++bit)
			current = FeAdd(current, current);
		return current;
	}();
	return value;
}

LimbArray FeToMont(const LimbArray &a)
{
	return FeMontMul(a, MontR2());
}

LimbArray FeFromMont(const LimbArray &a)
{
	constexpr LimbArray one = {1U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
	return FeMontMul(a, one);
}

LimbArray FeMontPow(const LimbArray &baseMont, const LimbArray &exponent)
{
	LimbArray result = P256_R_MOD_P; // 1 in Montgomery form.
	for (int limb = 7; limb >= 0; --limb)
	{
		for (int bit = 31; bit >= 0; --bit)
		{
			result = FeMontMul(result, result);
			const LimbArray multiplied = FeMontMul(result, baseMont);
			result = SelectLimbs(result, multiplied, (exponent[static_cast<std::size_t>(limb)] >> bit) & 1U);
		}
	}
	return result;
}

LimbArray FeMontInv(const LimbArray &aMont)
{
	return FeMontPow(aMont, P256_P_MINUS_2);
}

LimbArray FeMontSqrt(const LimbArray &aMont)
{
	return FeMontPow(aMont, P256_SQRT_EXP);
}

LimbArray BytesToLimbs(const std::uint8_t *bytes)
{
	LimbArray limbs{};
	for (std::size_t index = 0; index < 8U; ++index)
	{
		const std::size_t offset = (7U - index) * 4U;
		limbs[index] = (static_cast<std::uint32_t>(bytes[offset]) << 24U)
			| (static_cast<std::uint32_t>(bytes[offset + 1U]) << 16U)
			| (static_cast<std::uint32_t>(bytes[offset + 2U]) << 8U)
			| static_cast<std::uint32_t>(bytes[offset + 3U]);
	}
	return limbs;
}

void LimbsToBytes(const LimbArray &limbs, std::uint8_t *bytes)
{
	for (std::size_t index = 0; index < 8U; ++index)
	{
		const std::size_t offset = (7U - index) * 4U;
		const std::uint32_t value = limbs[index];
		bytes[offset] = static_cast<std::uint8_t>((value >> 24U) & 0xffU);
		bytes[offset + 1U] = static_cast<std::uint8_t>((value >> 16U) & 0xffU);
		bytes[offset + 2U] = static_cast<std::uint8_t>((value >> 8U) & 0xffU);
		bytes[offset + 3U] = static_cast<std::uint8_t>(value & 0xffU);
	}
}

struct ProjectivePoint
{
	LimbArray x{};
	LimbArray y{};
	LimbArray z{};
};

ProjectivePoint PointInfinity()
{
	ProjectivePoint point{};
	point.y = P256_R_MOD_P; // (0, 1, 0) in Montgomery form.
	return point;
}

ProjectivePoint SelectPoint(const ProjectivePoint &whenZero, const ProjectivePoint &whenOne, std::uint32_t bit)
{
	ProjectivePoint out{};
	out.x = SelectLimbs(whenZero.x, whenOne.x, bit);
	out.y = SelectLimbs(whenZero.y, whenOne.y, bit);
	out.z = SelectLimbs(whenZero.z, whenOne.z, bit);
	return out;
}

const LimbArray &MontB()
{
	static const LimbArray value = FeToMont(P256_B);
	return value;
}

// Renes-Costello-Batina (2015) Algorithm 4: complete projective addition for short Weierstrass curves with a = -3.
ProjectivePoint PointAdd(const ProjectivePoint &p, const ProjectivePoint &q)
{
	const LimbArray &b = MontB();
	LimbArray t0 = FeMontMul(p.x, q.x);
	LimbArray t1 = FeMontMul(p.y, q.y);
	LimbArray t2 = FeMontMul(p.z, q.z);
	LimbArray t3 = FeAdd(p.x, p.y);
	LimbArray t4 = FeAdd(q.x, q.y);
	t3 = FeMontMul(t3, t4);
	t4 = FeAdd(t0, t1);
	t3 = FeSub(t3, t4);
	t4 = FeAdd(p.y, p.z);
	LimbArray x3 = FeAdd(q.y, q.z);
	t4 = FeMontMul(t4, x3);
	x3 = FeAdd(t1, t2);
	t4 = FeSub(t4, x3);
	x3 = FeAdd(p.x, p.z);
	LimbArray y3 = FeAdd(q.x, q.z);
	x3 = FeMontMul(x3, y3);
	y3 = FeAdd(t0, t2);
	y3 = FeSub(x3, y3);
	LimbArray z3 = FeMontMul(b, t2);
	x3 = FeSub(y3, z3);
	z3 = FeAdd(x3, x3);
	x3 = FeAdd(x3, z3);
	z3 = FeSub(t1, x3);
	x3 = FeAdd(t1, x3);
	y3 = FeMontMul(b, y3);
	t1 = FeAdd(t2, t2);
	t2 = FeAdd(t1, t2);
	y3 = FeSub(y3, t2);
	y3 = FeSub(y3, t0);
	t1 = FeAdd(y3, y3);
	y3 = FeAdd(t1, y3);
	t1 = FeAdd(t0, t0);
	t0 = FeAdd(t1, t0);
	t0 = FeSub(t0, t2);
	t1 = FeMontMul(t4, y3);
	t2 = FeMontMul(t0, y3);
	y3 = FeMontMul(x3, z3);
	y3 = FeAdd(y3, t2);
	x3 = FeMontMul(t3, x3);
	x3 = FeSub(x3, t1);
	z3 = FeMontMul(t4, z3);
	t1 = FeMontMul(t3, t0);
	z3 = FeAdd(z3, t1);
	return ProjectivePoint{x3, y3, z3};
}

ProjectivePoint PointNeg(const ProjectivePoint &p)
{
	return ProjectivePoint{p.x, FeNeg(p.y), p.z};
}

ProjectivePoint PointMul(const LimbArray &scalar, const ProjectivePoint &base)
{
	ProjectivePoint result = PointInfinity();
	for (int limb = 7; limb >= 0; --limb)
	{
		for (int bit = 31; bit >= 0; --bit)
		{
			result = PointAdd(result, result);
			const ProjectivePoint added = PointAdd(result, base);
			result = SelectPoint(result, added, (scalar[static_cast<std::size_t>(limb)] >> bit) & 1U);
		}
	}
	return result;
}

bool IsOnCurveMont(const LimbArray &xMont, const LimbArray &yMont)
{
	const LimbArray y2 = FeMontMul(yMont, yMont);
	const LimbArray x2 = FeMontMul(xMont, xMont);
	const LimbArray x3 = FeMontMul(x2, xMont);
	const LimbArray twoX = FeAdd(xMont, xMont);
	const LimbArray threeX = FeAdd(twoX, xMont);
	const LimbArray rhs = FeAdd(FeSub(x3, threeX), MontB());
	return LimbsEqual(y2, rhs);
}

bool DecodeUncompressedPoint(const remote::RDSSpake2Point &encoded, ProjectivePoint *point)
{
	if (point == nullptr || encoded[0] != 0x04U)
		return false;
	const LimbArray x = BytesToLimbs(encoded.data() + 1U);
	const LimbArray y = BytesToLimbs(encoded.data() + 33U);
	if (!LimbsLessThan(x, P256_P) || !LimbsLessThan(y, P256_P))
		return false;
	const LimbArray xMont = FeToMont(x);
	const LimbArray yMont = FeToMont(y);
	if (!IsOnCurveMont(xMont, yMont))
		return false;
	point->x = xMont;
	point->y = yMont;
	point->z = P256_R_MOD_P;
	return true;
}

bool EncodeUncompressedPoint(const ProjectivePoint &point, remote::RDSSpake2Point *encoded)
{
	if (encoded == nullptr || LimbsIsZero(point.z))
		return false;
	const LimbArray zInv = FeMontInv(point.z);
	const LimbArray xMont = FeMontMul(point.x, zInv);
	const LimbArray yMont = FeMontMul(point.y, zInv);
	if (!IsOnCurveMont(xMont, yMont))
		return false;
	const LimbArray x = FeFromMont(xMont);
	const LimbArray y = FeFromMont(yMont);
	(*encoded)[0] = 0x04U;
	LimbsToBytes(x, encoded->data() + 1U);
	LimbsToBytes(y, encoded->data() + 33U);
	return true;
}

bool DecompressPoint(const std::array<std::uint8_t, 33> &compressed, ProjectivePoint *point)
{
	if (point == nullptr || (compressed[0] != 0x02U && compressed[0] != 0x03U))
		return false;
	const LimbArray x = BytesToLimbs(compressed.data() + 1U);
	if (!LimbsLessThan(x, P256_P))
		return false;
	const LimbArray xMont = FeToMont(x);
	const LimbArray x2 = FeMontMul(xMont, xMont);
	const LimbArray x3 = FeMontMul(x2, xMont);
	const LimbArray threeX = FeAdd(FeAdd(xMont, xMont), xMont);
	const LimbArray rhs = FeAdd(FeSub(x3, threeX), MontB());
	LimbArray yMont = FeMontSqrt(rhs);
	if (!LimbsEqual(FeMontMul(yMont, yMont), rhs))
		return false;
	const LimbArray y = FeFromMont(yMont);
	const std::uint32_t expectedOdd = compressed[0] == 0x03U ? 1U : 0U;
	const std::uint32_t actualOdd = y[0] & 1U;
	yMont = SelectLimbs(yMont, FeNeg(yMont), expectedOdd ^ actualOdd);
	point->x = xMont;
	point->y = yMont;
	point->z = P256_R_MOD_P;
	return true;
}

ProjectivePoint GeneratorG()
{
	static const ProjectivePoint value = []() {
		ProjectivePoint g{};
		g.x = FeToMont(P256_GX);
		g.y = FeToMont(P256_GY);
		g.z = P256_R_MOD_P;
		return g;
	}();
	return value;
}

bool GeneratorM(ProjectivePoint *point)
{
	static ProjectivePoint cached{};
	static const bool ready = DecompressPoint(RFC9382_M_COMPRESSED, &cached);
	if (!ready || point == nullptr)
		return false;
	*point = cached;
	return true;
}

bool GeneratorN(ProjectivePoint *point)
{
	static ProjectivePoint cached{};
	static const bool ready = DecompressPoint(RFC9382_N_COMPRESSED, &cached);
	if (!ready || point == nullptr)
		return false;
	*point = cached;
	return true;
}

bool IsValidNonZeroScalar(const remote::RDSSpake2Scalar &scalarBytes, LimbArray *scalar)
{
	const LimbArray value = BytesToLimbs(scalarBytes.data());
	if (LimbsIsZero(value) || !LimbsLessThan(value, P256_N))
		return false;
	if (scalar != nullptr)
		*scalar = value;
	return true;
}

// Constant-time reduction of 48 big-endian bytes into [1, n - 1] (RFC 9382 Section 3.2).
void Reduce48BytesToNonZeroScalar(const std::array<std::uint8_t, 48> &uniform, remote::RDSSpake2Scalar *scalar)
{
	LimbArray rem{};
	for (std::uint8_t byte : uniform)
	{
		for (int bit = 7; bit >= 0; --bit)
		{
			std::uint32_t carry = (static_cast<std::uint32_t>(byte) >> bit) & 1U;
			for (std::size_t index = 0; index < 8U; ++index)
			{
				const std::uint32_t nextCarry = rem[index] >> 31U;
				rem[index] = (rem[index] << 1U) | carry;
				carry = nextCarry;
			}
			LimbArray reduced{};
			const std::uint32_t borrow = SubRaw(rem, P256_N_MINUS_1, &reduced);
			const std::uint32_t useReduced = carry | (borrow ^ 1U);
			rem = SelectLimbs(rem, reduced, useReduced);
		}
	}
	constexpr LimbArray one = {1U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
	LimbArray result{};
	AddRaw(rem, one, &result);
	LimbsToBytes(result, scalar->data());
	SecureZeroMemory(rem.data(), sizeof(rem));
	SecureZeroMemory(result.data(), sizeof(result));
}

} // namespace

namespace remote
{

bool DeriveSpake2PasswordScalar(
	const RDSSha256Digest &accessBinding,
	RDSSpake2Scalar *scalar)
{
	if (scalar == nullptr || accessBinding == RDSSha256Digest{})
		return false;
	std::array<std::uint8_t, 48> expanded{};
	constexpr std::array<std::uint8_t, 16> salt = {
		'g', 'o', 'g', 'o', 'g', 'o', 'f', 'l', 'o', 'w', 'e', 'r', '-', 's', 'p', '3'
	};
	const RDSHkdfResult derived = DeriveHkdfSha256(
		accessBinding.data(),
		accessBinding.size(),
		salt.data(),
		salt.size(),
		SPAKE2_W_HKDF_INFO.data(),
		SPAKE2_W_HKDF_INFO.size(),
		expanded.data(),
		expanded.size());
	if (derived != RDSHkdfResult::SuccessHkdfResult)
	{
		SecureZeroMemory(expanded.data(), expanded.size());
		return false;
	}
	Reduce48BytesToNonZeroScalar(expanded, scalar);
	SecureZeroMemory(expanded.data(), expanded.size());
	return true;
}

bool ComputeSpake2ShareWithScalar(
	RDSSpake2Role role,
	const RDSSpake2Scalar &ephemeralScalar,
	const RDSSpake2Scalar &passwordScalar,
	RDSSpake2Point *blindedShare)
{
	if (blindedShare == nullptr)
		return false;
	LimbArray x{};
	LimbArray w{};
	ProjectivePoint maskGenerator{};
	if (!IsValidNonZeroScalar(ephemeralScalar, &x)
		|| !IsValidNonZeroScalar(passwordScalar, &w)
		|| !(role == RDSSpake2Role::ClientSpake2Role ? GeneratorM(&maskGenerator) : GeneratorN(&maskGenerator)))
	{
		SecureZeroMemory(x.data(), sizeof(x));
		SecureZeroMemory(w.data(), sizeof(w));
		return false;
	}
	const ProjectivePoint ephemeralPoint = PointMul(x, GeneratorG());
	const ProjectivePoint maskPoint = PointMul(w, maskGenerator);
	const ProjectivePoint share = PointAdd(ephemeralPoint, maskPoint);
	SecureZeroMemory(x.data(), sizeof(x));
	SecureZeroMemory(w.data(), sizeof(w));
	return EncodeUncompressedPoint(share, blindedShare);
}

bool GenerateSpake2Share(
	RDSSpake2Role role,
	const RDSSpake2Scalar &passwordScalar,
	RDSSpake2Scalar *ephemeralScalar,
	RDSSpake2Point *blindedShare)
{
	if (ephemeralScalar == nullptr || blindedShare == nullptr)
		return false;
	std::array<std::uint8_t, 48> randomBytes{};
	if (!BCRYPT_SUCCESS(BCryptGenRandom(
		nullptr,
		randomBytes.data(),
		static_cast<ULONG>(randomBytes.size()),
		BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
	{
		return false;
	}
	Reduce48BytesToNonZeroScalar(randomBytes, ephemeralScalar);
	SecureZeroMemory(randomBytes.data(), randomBytes.size());
	if (!ComputeSpake2ShareWithScalar(role, *ephemeralScalar, passwordScalar, blindedShare))
	{
		SecureZeroMemory(ephemeralScalar->data(), ephemeralScalar->size());
		return false;
	}
	return true;
}

bool ComputeSpake2SharedPoint(
	RDSSpake2Role role,
	const RDSSpake2Scalar &ephemeralScalar,
	const RDSSpake2Scalar &passwordScalar,
	const RDSSpake2Point &peerBlindedShare,
	RDSSpake2Point *sharedPoint)
{
	if (sharedPoint == nullptr)
		return false;
	LimbArray x{};
	LimbArray w{};
	ProjectivePoint peerPoint{};
	ProjectivePoint peerMaskGenerator{};
	if (!IsValidNonZeroScalar(ephemeralScalar, &x)
		|| !IsValidNonZeroScalar(passwordScalar, &w)
		|| !DecodeUncompressedPoint(peerBlindedShare, &peerPoint)
		|| !(role == RDSSpake2Role::ClientSpake2Role ? GeneratorN(&peerMaskGenerator) : GeneratorM(&peerMaskGenerator)))
	{
		SecureZeroMemory(x.data(), sizeof(x));
		SecureZeroMemory(w.data(), sizeof(w));
		return false;
	}
	const ProjectivePoint maskPoint = PointMul(w, peerMaskGenerator);
	const ProjectivePoint unblinded = PointAdd(peerPoint, PointNeg(maskPoint));
	if (LimbsIsZero(unblinded.z))
	{
		SecureZeroMemory(x.data(), sizeof(x));
		SecureZeroMemory(w.data(), sizeof(w));
		return false;
	}
	const ProjectivePoint zPoint = PointMul(x, unblinded);
	SecureZeroMemory(x.data(), sizeof(x));
	SecureZeroMemory(w.data(), sizeof(w));
	return EncodeUncompressedPoint(zPoint, sharedPoint);
}

void RDSSpake2KeySchedule::clear()
{
	SecureZeroMemory(encryptionKey.data(), encryptionKey.size());
	SecureZeroMemory(confirmationRootKey.data(), confirmationRootKey.size());
	SecureZeroMemory(clientConfirmKey.data(), clientConfirmKey.size());
	SecureZeroMemory(serverConfirmKey.data(), serverConfirmKey.size());
	SecureZeroMemory(clientConfirmation.data(), clientConfirmation.size());
	SecureZeroMemory(serverConfirmation.data(), serverConfirmation.size());
	SecureZeroMemory(transcriptDigest.data(), transcriptDigest.size());
}

bool DeriveSpake2KeySchedule(
	const std::uint8_t *idA,
	std::size_t idALength,
	const std::uint8_t *idB,
	std::size_t idBLength,
	const RDSSpake2Point &shareA,
	const RDSSpake2Point &shareB,
	const RDSSpake2Point &sharedPoint,
	const RDSSpake2Scalar &passwordScalar,
	const std::uint8_t *aad,
	std::size_t aadLength,
	RDSSpake2KeySchedule *schedule)
{
	if (schedule == nullptr
		|| (idA == nullptr && idALength != 0)
		|| (idB == nullptr && idBLength != 0)
		|| (aad == nullptr && aadLength != 0))
	{
		return false;
	}
	schedule->clear();

	// RFC 9382 Section 3.3: TT = len(A) || A || len(B) || B || len(pA) || pA || len(pB) || pB || len(K) || K || len(w) || w
	std::vector<std::uint8_t> transcript;
	transcript.reserve(
		6U * sizeof(std::uint64_t) + idALength + idBLength
		+ shareA.size() + shareB.size() + sharedPoint.size() + passwordScalar.size());
	AppendLengthPrefixed(idA, idALength, &transcript);
	AppendLengthPrefixed(idB, idBLength, &transcript);
	AppendLengthPrefixed(shareA.data(), shareA.size(), &transcript);
	AppendLengthPrefixed(shareB.data(), shareB.size(), &transcript);
	AppendLengthPrefixed(sharedPoint.data(), sharedPoint.size(), &transcript);
	AppendLengthPrefixed(passwordScalar.data(), passwordScalar.size(), &transcript);

	RDSSha256Digest ttDigest{};
	if (ComputeSha256(transcript.data(), transcript.size(), &ttDigest)
		!= RDSCryptoHashResult::SuccessCryptoHashResult)
	{
		SecureZeroMemory(transcript.data(), transcript.size());
		return false;
	}

	// RFC 9382 Section 3.4: Ke || Ka = Hash(TT), |Ke| = |Ka| = |Hash|/2 = 16 bytes for SHA-256.
	std::copy_n(ttDigest.begin(), SPAKE2_HALF_HASH_SIZE, schedule->encryptionKey.begin());
	std::copy_n(ttDigest.begin() + SPAKE2_HALF_HASH_SIZE, SPAKE2_HALF_HASH_SIZE, schedule->confirmationRootKey.begin());
	schedule->transcriptDigest = ttDigest;
	SecureZeroMemory(ttDigest.data(), ttDigest.size());

	// RFC 9382 Section 4: KcA || KcB = HKDF(salt=nil, IKM=Ka, info="ConfirmationKeys" || AAD, L=32)
	constexpr std::array<std::uint8_t, 16> CONFIRMATION_KEYS_LABEL = {
		'C', 'o', 'n', 'f', 'i', 'r', 'm', 'a', 't', 'i', 'o', 'n', 'K', 'e', 'y', 's'
	};
	std::vector<std::uint8_t> info;
	info.reserve(CONFIRMATION_KEYS_LABEL.size() + aadLength);
	info.insert(info.end(), CONFIRMATION_KEYS_LABEL.begin(), CONFIRMATION_KEYS_LABEL.end());
	if (aadLength != 0)
		info.insert(info.end(), aad, aad + aadLength);

	std::array<std::uint8_t, SPAKE2_HALF_HASH_SIZE * 2U> confirmKeys{};
	const RDSHkdfResult kdfResult = DeriveHkdfSha256(
		schedule->confirmationRootKey.data(),
		schedule->confirmationRootKey.size(),
		nullptr,
		0,
		info.data(),
		info.size(),
		confirmKeys.data(),
		confirmKeys.size());
	SecureZeroMemory(info.data(), info.size());
	if (kdfResult != RDSHkdfResult::SuccessHkdfResult)
	{
		SecureZeroMemory(transcript.data(), transcript.size());
		SecureZeroMemory(confirmKeys.data(), confirmKeys.size());
		schedule->clear();
		return false;
	}
	std::copy_n(confirmKeys.begin(), SPAKE2_HALF_HASH_SIZE, schedule->clientConfirmKey.begin());
	std::copy_n(confirmKeys.begin() + SPAKE2_HALF_HASH_SIZE, SPAKE2_HALF_HASH_SIZE, schedule->serverConfirmKey.begin());
	SecureZeroMemory(confirmKeys.data(), confirmKeys.size());

	// RFC 9382 Section 4: cA = HMAC-SHA256(KcA, TT), cB = HMAC-SHA256(KcB, TT)
	const bool macOk =
		ComputeHmacSha256(
			schedule->clientConfirmKey.data(),
			schedule->clientConfirmKey.size(),
			transcript.data(),
			transcript.size(),
			&schedule->clientConfirmation) == RDSCryptoHashResult::SuccessCryptoHashResult
		&& ComputeHmacSha256(
			schedule->serverConfirmKey.data(),
			schedule->serverConfirmKey.size(),
			transcript.data(),
			transcript.size(),
			&schedule->serverConfirmation) == RDSCryptoHashResult::SuccessCryptoHashResult;
	SecureZeroMemory(transcript.data(), transcript.size());
	if (!macOk)
	{
		schedule->clear();
		return false;
	}
	return true;
}

bool GetSpake2Generators(
	RDSSpake2Point *generatorM,
	RDSSpake2Point *generatorN)
{
	ProjectivePoint m{};
	ProjectivePoint n{};
	return generatorM != nullptr && generatorN != nullptr
		&& GeneratorM(&m) && GeneratorN(&n)
		&& EncodeUncompressedPoint(m, generatorM)
		&& EncodeUncompressedPoint(n, generatorN);
}

} // namespace remote
