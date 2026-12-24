#include <gtest/gtest.h>

#include <algorithm>
#include <any>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>

#include "rdb/convertTypes.hpp"
#include "rdb/descriptor.hpp"
#include "rdb/payload.hpp"

// Tests intentionally access optionals and raw buffers directly to validate low-level payload behavior.
// NOLINTBEGIN(bugprone-unchecked-optional-access,modernize-avoid-c-arrays)

static_assert(std::is_same_v<decltype(std::declval<rdb::payload &>().span()), std::span<uint8_t>>);
static_assert(std::is_same_v<decltype(std::declval<const rdb::payload &>().span()), std::span<const uint8_t>>);

TEST(payload, position_conversion_case_3_with_payload) {
  // covers: payload.payload.1~1, payload.payload.2~1
  auto desc1{rdb::Descriptor("ByteW", 1, 1, rdb::BYTE) +    //
             rdb::Descriptor("Control", 1, 3, rdb::BYTE) +  //
             rdb::Descriptor("TLen", 4, 1, rdb::INTEGER) +  //
             rdb::Descriptor("Name", 1, 10, rdb::STRING)};

  rdb::payload payload(desc1);

  payload.setItem(0, 145);
  payload.setItem(1, static_cast<uint8_t>(24));
  payload.setItem(2, static_cast<uint8_t>(25));
  payload.setItem(3, static_cast<uint8_t>(26));
  payload.setItem(4, 2000);
  payload.setItem(5, std::string("test"));

  EXPECT_TRUE(std::any_cast<uint8_t>(payload.getItem(0).value()) == 145);  // NOLINT(bugprone-unchecked-optional-access)
  EXPECT_TRUE(std::any_cast<uint8_t>(payload.getItem(1).value()) == 24);   // NOLINT(bugprone-unchecked-optional-access)
  EXPECT_TRUE(std::any_cast<uint8_t>(payload.getItem(2).value()) == 25);   // NOLINT(bugprone-unchecked-optional-access)
  EXPECT_TRUE(std::any_cast<uint8_t>(payload.getItem(3).value()) == 26);   // NOLINT(bugprone-unchecked-optional-access)
  EXPECT_TRUE(std::any_cast<int>(payload.getItem(4).value()) == 2000);     // NOLINT(bugprone-unchecked-optional-access)
  EXPECT_TRUE(std::any_cast<std::string>(payload.getItem(5).value()) ==
              std::string("test"));  // NOLINT(bugprone-unchecked-optional-access)

  std::stringstream coutstring;
  coutstring << rdb::singleLineFormat << payload;
  EXPECT_TRUE("{ ByteW:145 Control:24 25 26 TLen:2000 Name:test }" == coutstring.str());
}

TEST(payload, null_can_be_cleared_by_writing_value) {
  // covers: payload.payload.4~1
  auto desc = rdb::Descriptor("v", 4, 1, rdb::INTEGER);
  rdb::payload payload(desc);

  payload.setItem(0, std::nullopt);
  EXPECT_FALSE(payload.getItem(0).has_value());

  payload.setItem(0, 123);
  ASSERT_TRUE(payload.getItem(0).has_value());
  EXPECT_EQ(std::any_cast<int>(payload.getItem(0).value()), 123);
}

TEST(payload, nullopt_writes_integer_fallback_to_memory) {
  auto desc = rdb::Descriptor("v", 4, 1, rdb::INTEGER);
  rdb::payload payload(desc);

  payload.setItem(0, 123456);
  payload.setItem(0, std::nullopt);

  int raw = -1;
  std::memcpy(&raw, payload.span().data(), sizeof(int));
  EXPECT_EQ(raw, 0);
  EXPECT_FALSE(payload.getItem(0).has_value());
}

TEST(payload, conversion_failure_and_nullopt_write_typed_fallback_bytes) {
  // covers: payload.payload.4~1, payload.payload.5~1
  const rdb::Descriptor descriptor{{"r", 8, 1, rdb::RATIONAL}, {"i", 4, 1, rdb::INTEGER}, {"b", 1, 1, rdb::BYTE}};
  std::vector<uint8_t> expected(13, 0);
  const int32_t denominator = 1;
  std::memcpy(expected.data() + 4, &denominator, sizeof(denominator));
  for (const bool explicitNull : {false, true}) {
    rdb::payload value(descriptor);
    value.setItem(0, boost::rational<int>(7, 3));
    value.setItem(1, 99);
    value.setItem(2, 255);
    for (int i = 0; i < 3; ++i) {
      if (explicitNull)
        value.setItem(i, std::nullopt);
      else
        value.setItem(i, std::vector<int>{1, 2});
      EXPECT_FALSE(value.getItem(i).has_value());
    }
    EXPECT_EQ(std::vector<uint8_t>(value.span().begin(), value.span().end()), expected);
    EXPECT_EQ(value.getNullBitset(), (std::vector<bool>{true, true, true}));
    value.setItem(1, std::string("12tail"));
    EXPECT_FALSE(value.getItem(1).has_value());
    value.setItem(1, std::string("12"));
    EXPECT_EQ(std::any_cast<int>(value.getItem(1).value()), 12);
    EXPECT_EQ(value.getNullBitset(), (std::vector<bool>{true, false, true}));
    value.setItem(2, std::string("256"));
    EXPECT_FALSE(value.getItem(2).has_value());
    EXPECT_EQ(value.span()[12], 0);
  }
}

TEST(payload, nullopt_writes_string_fallback_to_memory) {
  // covers: payload.payload.4~1
  auto desc = rdb::Descriptor("name", 1, 6, rdb::STRING);
  rdb::payload payload(desc);

  payload.setItem(0, std::string("abcde"));
  payload.setItem(0, std::nullopt);

  auto bytes = payload.span().subspan(0, 6);
  EXPECT_TRUE(std::all_of(bytes.begin(), bytes.end(), [](uint8_t b) { return b == 0; }));
  EXPECT_FALSE(payload.getItem(0).has_value());
}

// Napisy dluzsze niz bufor SSO: setItemVT czyta napis przez referencje do wartosci, wiec
// przyciecie i dopelnienie zerami musza dzialac takze na buforze ze sterty.
TEST(payload, string_truncated_then_overwritten_with_shorter_is_zero_padded) {
  // covers: payload.payload.6~1
  auto desc = rdb::Descriptor("name", 1, 8, rdb::STRING);
  rdb::payload payload(desc);

  payload.setItem(0, std::string("abcdefghijklmnopqrstuvwxyz0123"));
  const auto truncated = payload.span().subspan(0, 8);
  EXPECT_EQ(std::string(truncated.begin(), truncated.end()), "abcdefgh");

  payload.setItem(0, std::string("ab"));
  const auto padded = payload.span().subspan(0, 8);
  EXPECT_EQ(padded[0], 'a');
  EXPECT_EQ(padded[1], 'b');
  EXPECT_TRUE(std::all_of(padded.begin() + 2, padded.end(), [](uint8_t b) { return b == 0; }));
  EXPECT_EQ(std::any_cast<std::string>(payload.getItem(0).value()), "ab");
}

TEST(payload, null_type_round_trips_as_monostate) {
  // covers: payload.payload.3~1, payload.payload.13~1
  auto desc = rdb::Descriptor("nothing", 0, 1, rdb::NULLTYPE);
  rdb::payload payload(desc);

  auto value = payload.getItem(0);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(value->type(), typeid(std::monostate));

  payload.setItem(0, std::any(std::monostate{}));
  auto rewritten = payload.getItem(0);
  ASSERT_TRUE(rewritten.has_value());
  EXPECT_EQ(rewritten->type(), typeid(std::monostate));

  std::stringstream out;
  out << rdb::singleLineFormat << payload;
  EXPECT_EQ(out.str(), "{ nothing:null }");
}

TEST(payload, add_preserves_null_flags) {
  // covers: payload.payload.12~1
  auto leftDesc  = rdb::Descriptor("a", 4, 1, rdb::INTEGER);
  auto rightDesc = rdb::Descriptor("b", 4, 1, rdb::INTEGER);

  rdb::payload left(leftDesc);
  rdb::payload right(rightDesc);

  left.setItem(0, std::nullopt);
  right.setItem(0, 777);

  auto merged = left + right;

  EXPECT_FALSE(merged.getItem(0).has_value());
  ASSERT_TRUE(merged.getItem(1).has_value());
  EXPECT_EQ(std::any_cast<int>(merged.getItem(1).value()), 777);
}

TEST(payload, add_operator) {
  // covers: payload.payload.12~1
  auto data1{rdb::Descriptor("Name", 1, 10, rdb::STRING) +  //
             rdb::Descriptor("Control", 1, 1, rdb::BYTE) +  //
             rdb::Descriptor("ll", 4, 1, rdb::INTEGER) +    //
             rdb::Descriptor("TLen", 4, 1, rdb::INTEGER)};

  union dataPayload {
    uint8_t ptr[19];
    struct __attribute__((packed)) {
      char Name[10];    // 10
      uint8_t Control;  // 1
      int ll;           // 4
      int TLen;         // 4
    };
  };

  auto data2{rdb::Descriptor("TLen2", 4, 1, rdb::INTEGER)};

  rdb::payload data1Payload(data1);

  data1Payload.setItem(0, std::string("test"));
  data1Payload.setItem(1, static_cast<uint8_t>(24));
  data1Payload.setItem(2, 2000);
  data1Payload.setItem(3, 3333);

  std::any Name_    = data1Payload.getItem(0).value();
  std::any Control_ = data1Payload.getItem(1).value();
  std::any ll_      = data1Payload.getItem(2).value();
  std::any TLen_    = data1Payload.getItem(3).value();

  dataPayload var;

  std::memcpy(&var, data1Payload.span().data(), 19);

  EXPECT_TRUE(var.ll == std::any_cast<int>(ll_));
  EXPECT_TRUE(var.TLen == std::any_cast<int>(TLen_));

  rdb::payload data2Payload(data2);
  data2Payload.setItem(0, 4004);

  EXPECT_TRUE(std::any_cast<int>(data1Payload.getItem(2).value()) == 2000);

  rdb::payload data3Payload;

  data3Payload = data1Payload + data2Payload;

  EXPECT_TRUE(std::any_cast<std::string>(data3Payload.getItem(0).value()) == "test");
  EXPECT_TRUE(std::any_cast<uint8_t>(data3Payload.getItem(1).value()) == 24);
  EXPECT_TRUE(std::any_cast<int>(data3Payload.getItem(2).value()) == 2000);
  EXPECT_TRUE(std::any_cast<int>(data3Payload.getItem(3).value()) == 3333);
  EXPECT_TRUE(std::any_cast<int>(data3Payload.getItem(4).value()) == 4004);
}

TEST(payload, operator_ostream_emits_null_for_null_field) {
  // covers: payload.payload.13~1
  auto desc = rdb::Descriptor("x", 4, 1, rdb::INTEGER);
  rdb::payload p(desc);

  p.setItem(0, std::nullopt);

  std::stringstream out;
  out << rdb::singleLineFormat << p;
  EXPECT_EQ(out.str(), "{ x:null }");
}

TEST(payload, operator_ostream_mixed_null_and_value) {
  // covers: payload.payload.8~3
  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER) +  //
              rdb::Descriptor("b", 4, 1, rdb::INTEGER);
  rdb::payload p(desc);

  p.setItem(0, std::nullopt);
  p.setItem(1, 42);

  std::stringstream out;
  out << rdb::singleLineFormat << p;
  EXPECT_EQ(out.str(), "{ a:null b:42 }");
}

TEST(payload, get_and_set_null_bitset_round_trips) {
  auto desc = rdb::Descriptor("a", 4, 1, rdb::INTEGER) +  //
              rdb::Descriptor("b", 4, 1, rdb::INTEGER);
  rdb::payload p(desc);

  p.setItem(0, 10);
  p.setItem(1, 20);

  const std::vector<bool> nulls = {true, false};
  p.setNullBitset(nulls);

  EXPECT_EQ(p.getNullBitset(), nulls);
  EXPECT_FALSE(p.getItem(0).has_value());
  ASSERT_TRUE(p.getItem(1).has_value());
  EXPECT_EQ(std::any_cast<int>(p.getItem(1).value()), 20);
}

TEST(payload, copy_constructor_preserves_null_bitset) {
  // covers: payload.payload.10~1
  auto desc = rdb::Descriptor("v", 4, 1, rdb::INTEGER);
  rdb::payload original(desc);
  original.setItem(0, std::nullopt);

  rdb::payload copy(original);

  EXPECT_FALSE(copy.getItem(0).has_value());
  EXPECT_EQ(copy.getNullBitset(), original.getNullBitset());
}

TEST(payload, copy_assignment_preserves_null_bitset) {
  // covers: payload.payload.10~1
  auto desc = rdb::Descriptor("v", 4, 1, rdb::INTEGER);
  rdb::payload original(desc);
  original.setItem(0, std::nullopt);

  rdb::payload assigned;
  assigned = original;

  EXPECT_FALSE(assigned.getItem(0).has_value());
  EXPECT_EQ(assigned.getNullBitset(), original.getNullBitset());
}

TEST(payload, operator_ostream_null_string_field) {
  auto desc = rdb::Descriptor("name", 1, 8, rdb::STRING);
  rdb::payload p(desc);

  p.setItem(0, std::nullopt);

  std::stringstream out;
  out << rdb::singleLineFormat << p;
  EXPECT_EQ(out.str(), "{ name:null }");
}

TEST(payload, operator_ostream_rational_field) {
  // covers: payload.payload.8~3
  auto desc = rdb::Descriptor("ratio", static_cast<int>(sizeof(boost::rational<int>)), 1, rdb::RATIONAL);
  rdb::payload p(desc);

  p.setItem(0, boost::rational<int>(3, 4));

  std::stringstream out;
  out << rdb::singleLineFormat << p;
  EXPECT_EQ(out.str(), "{ ratio:3/4 }");
}

// P1-E0 (speed_improvement): parytet wariantowego interfejsu getItemVT/setItemVT
// z any-owym getItem/setItem. getItemVT musi dawac dokladnie any_to_variant_cast(
// getItem), a setItemVT musi zapisac te same bajty co setItem. To bramka
// bezpieczenstwa przed przelaczeniem goracych sciezek na interfejs wariantowy.
TEST(payload, vt_interface_roundtrip_matches_any_interface) {
  // covers: payload.payload.3~1
  auto desc = rdb::Descriptor("b", 1, 1, rdb::BYTE) +      //
              rdb::Descriptor("i", 4, 1, rdb::INTEGER) +   //
              rdb::Descriptor("u", 4, 1, rdb::UINT) +      //
              rdb::Descriptor("d", 8, 1, rdb::DOUBLE) +    //
              rdb::Descriptor("f", 4, 1, rdb::FLOAT) +     //
              rdb::Descriptor("r", 8, 1, rdb::RATIONAL) +  //
              rdb::Descriptor("s", 1, 8, rdb::STRING);

  // 1. Zapis any-owy, odczyt oboma -> getItemVT == any_to_variant_cast(getItem).
  rdb::payload a(desc);
  a.setItem(0, static_cast<uint8_t>(200));
  a.setItem(1, -12345);
  a.setItem(2, 54321U);
  a.setItem(3, 3.14159);
  a.setItem(4, 2.5F);
  a.setItem(5, boost::rational<int>(7, 3));
  a.setItem(6, std::string("hello"));

  for (int i = 0; i <= 6; ++i) {
    ASSERT_TRUE(a.getItem(i).has_value());
    ASSERT_TRUE(a.getItemVT(i).has_value());
    EXPECT_EQ(a.getItemVT(i).value(), any_to_variant_cast(a.getItem(i).value())) << "pole " << i;
  }

  // 2. Zapis wariantowy tych samych wartosci -> te same bajty i null-bitset co any-owy.
  rdb::payload v(desc);
  v.setItemVT(0, rdb::descFldVT{static_cast<uint8_t>(200)});
  v.setItemVT(1, rdb::descFldVT{-12345});
  v.setItemVT(2, rdb::descFldVT{54321U});
  v.setItemVT(3, rdb::descFldVT{3.14159});
  v.setItemVT(4, rdb::descFldVT{2.5F});
  v.setItemVT(5, rdb::descFldVT{boost::rational<int>(7, 3)});
  v.setItemVT(6, rdb::descFldVT{std::string("hello")});

  ASSERT_EQ(v.span().size(), a.span().size());
  EXPECT_TRUE(std::equal(a.span().begin(), a.span().end(), v.span().begin()));
  EXPECT_EQ(v.getNullBitset(), a.getNullBitset());
}

TEST(payload, vt_interface_null_matches_any_interface) {
  auto desc = rdb::Descriptor("i", 4, 1, rdb::INTEGER) + rdb::Descriptor("s", 1, 6, rdb::STRING);

  rdb::payload a(desc);
  a.setItem(0, std::nullopt);
  a.setItem(1, std::nullopt);

  rdb::payload v(desc);
  v.setItemVT(0, std::nullopt);
  v.setItemVT(1, std::nullopt);

  // nullopt: oba odczyty zwracaja brak wartosci, a fallback-bajty i null-bitset identyczne.
  EXPECT_FALSE(v.getItemVT(0).has_value());
  EXPECT_FALSE(v.getItemVT(1).has_value());
  EXPECT_FALSE(v.getItem(0).has_value());
  EXPECT_EQ(v.getNullBitset(), a.getNullBitset());
  ASSERT_EQ(v.span().size(), a.span().size());
  EXPECT_TRUE(std::equal(a.span().begin(), a.span().end(), v.span().begin()));
}

// getIntegralItem czyta pola BYTE/INTEGER tak samo jak getItemVT, tylko bez wariantu - takze
// element tablicy (indeks plaski), skraje zakresu int i NULL, ktory jest per WPIS deskryptora.
TEST(payload, integral_item_matches_vt_interface) {
  const auto desc{rdb::Descriptor("b", 1, 1, rdb::BYTE) +       //
                  rdb::Descriptor("i", 4, 1, rdb::INTEGER) +    //
                  rdb::Descriptor("arr", 4, 3, rdb::INTEGER) +  //
                  rdb::Descriptor("n", 4, 1, rdb::INTEGER)};

  rdb::payload p(desc);
  p.setItemVT(0, rdb::descFldVT{uint8_t{250}});
  p.setItemVT(1, rdb::descFldVT{std::numeric_limits<int>::min()});
  p.setItemVT(2, rdb::descFldVT{-7});
  p.setItemVT(3, rdb::descFldVT{0});
  p.setItemVT(4, rdb::descFldVT{std::numeric_limits<int>::max()});
  p.setItemVT(5, std::nullopt);

  ASSERT_TRUE(p.getIntegralItem(0).has_value());
  EXPECT_EQ(*p.getIntegralItem(0), int{std::get<uint8_t>(p.getItemVT(0).value())});
  for (int i = 1; i <= 4; ++i) {
    ASSERT_TRUE(p.getIntegralItem(i).has_value()) << "slot " << i;
    EXPECT_EQ(*p.getIntegralItem(i), std::get<int>(p.getItemVT(i).value())) << "slot " << i;
  }
  EXPECT_FALSE(p.getItemVT(5).has_value());
  EXPECT_FALSE(p.getIntegralItem(5).has_value());
}

// Wartosc bez odpowiednika w typie pola (1e30 do INTEGER, 300.0 do BYTE) zapisuje sie jako
// NULL - bit w nullBitset i bajty zastepcze, dokladnie jak nullopt - a nie jako liczba
// nasycona albo przycieta (narrowFloatTo w convertTypes.cc). Obie drogi zapisu naraz.
TEST(payload, out_of_range_float_writes_null_through_both_interfaces) {
  // covers: payload.payload.5~1
  auto desc = rdb::Descriptor("i", 4, 1, rdb::INTEGER) + rdb::Descriptor("b", 1, 1, rdb::BYTE);

  rdb::payload v(desc);
  v.setItemVT(0, rdb::descFldVT{123});  // wczesniejsza wartosc ma zostac zastapiona NULL-em
  v.setItemVT(0, rdb::descFldVT{1e30});
  v.setItemVT(1, rdb::descFldVT{300.0});
  EXPECT_FALSE(v.getItemVT(0).has_value());
  EXPECT_FALSE(v.getItemVT(1).has_value());

  rdb::payload a(desc);
  a.setItem(0, 123);
  a.setItem(0, std::any(1e30));
  a.setItem(1, std::any(300.0));
  EXPECT_FALSE(a.getItem(0).has_value());
  EXPECT_FALSE(a.getItem(1).has_value());

  rdb::payload n(desc);
  n.setItemVT(0, std::nullopt);
  n.setItemVT(1, std::nullopt);
  EXPECT_EQ(v.getNullBitset(), n.getNullBitset());
  EXPECT_EQ(a.getNullBitset(), n.getNullBitset());
  EXPECT_TRUE(std::equal(n.span().begin(), n.span().end(), v.span().begin()));
  EXPECT_TRUE(std::equal(n.span().begin(), n.span().end(), a.span().begin()));
}

TEST(payload, in_range_float_writes_value_truncated_toward_zero) {
  // covers: payload.payload.5~1
  auto desc = rdb::Descriptor("i", 4, 1, rdb::INTEGER);
  rdb::payload p(desc);
  p.setItemVT(0, rdb::descFldVT{-2.7});
  ASSERT_TRUE(p.getItemVT(0).has_value());
  EXPECT_EQ(std::get<int>(*p.getItemVT(0)), -2);
}

// Uklad pola RATIONAL w rekordzie - para int32 (licznik, mianownik), licznik pierwszy,
// 8 bajtow na wartosc. Jest to format ZEWNETRZNY: czytelnik artefaktu spoza silnika rozbiera
// te bajty wprost, a opis w dokumentacji (format-zapisu-danych/pliki.md, "Uklad pola RATIONAL")
// twierdzi dokladnie to. Do 2026-08-30 dokumentacja podawala 16 B i pare int64 - bledny opis
// przeszedl niezauwazony, bo nic go nie sprawdzalo. Ten test jest ta kontrola.
TEST(payload, rational_field_layout_is_two_int32_numerator_first) {
  // covers: payload.payload.1~1
  static_assert(sizeof(boost::rational<int>) == 2 * sizeof(int32_t));

  auto desc = rdb::Descriptor("ratio", static_cast<int>(sizeof(boost::rational<int>)), 1, rdb::RATIONAL);
  rdb::payload p(desc);
  p.setItem(0, boost::rational<int>(-8, 3));

  ASSERT_EQ(p.span().size(), 8U);

  int32_t numerator{}, denominator{};
  std::memcpy(&numerator, p.span().data(), sizeof(numerator));
  std::memcpy(&denominator, p.span().data() + sizeof(numerator), sizeof(denominator));
  EXPECT_EQ(numerator, -8);
  EXPECT_EQ(denominator, 3);

  // Bajty wprost - tak, jak widzi je hexdump artefaktu na maszynie little-endian.
  if constexpr (std::endian::native == std::endian::little) {
    const std::array<uint8_t, 8> expected{0xf8, 0xff, 0xff, 0xff, 0x03, 0x00, 0x00, 0x00};
    EXPECT_TRUE(std::equal(expected.begin(), expected.end(), p.span().begin()));
  }
}

// Niezmienniki postaci zapisanej: ulamek nieskracalny, mianownik dodatni, zero jako 0/1.
// Czytelnik artefaktu ma prawo na nich polegac i dokumentacja mu to obiecuje, wiec nie moga
// zaleze wylacznie od tego, ze boost normalizuje przy przypisaniu.
TEST(payload, rational_field_is_stored_in_normalized_form) {
  auto desc = rdb::Descriptor("ratio", static_cast<int>(sizeof(boost::rational<int>)), 1, rdb::RATIONAL);
  rdb::payload p(desc);

  const auto stored = [&p](boost::rational<int> value) {
    p.setItem(0, value);
    int32_t numerator{}, denominator{};
    std::memcpy(&numerator, p.span().data(), sizeof(numerator));
    std::memcpy(&denominator, p.span().data() + sizeof(numerator), sizeof(denominator));
    return std::make_pair(numerator, denominator);
  };

  EXPECT_EQ(stored(boost::rational<int>(6, 3)), std::make_pair(2, 1));    // skrocone
  EXPECT_EQ(stored(boost::rational<int>(0, 5)), std::make_pair(0, 1));    // zero jako 0/1
  EXPECT_EQ(stored(boost::rational<int>(1, -3)), std::make_pair(-1, 3));  // znak w liczniku
  EXPECT_EQ(stored(boost::rational<int>(7)), std::make_pair(7, 1));       // calkowita jako n/1
}

// Rekord wyzerowany, ale oznaczony jako NIE-NULL - dokladnie to, co zostawia fake-read w
// storage::read i co zostaje po uszkodzonym pliku na dysku. Do 2026-09-23 odczyt wypuszczal stad
// ulamek 0/0: stan, ktorego boost::rational zabrania, bo bajty trafialy do gotowego obiektu przez
// memcpy, z pominieciem konstruktora. Dalej dzielil przez zerowy gcd w checkedArith - SIGFPE na
// x86-64, wyjatek na arm64. Granica bajty -> obiekt jest jedynym miejscem, gdzie ten niezmiennik
// da sie ustanowic, wiec tutaj stoi test.
TEST(payload, rational_field_from_zeroed_record_reads_as_null) {
  auto desc = rdb::Descriptor("ratio", static_cast<int>(sizeof(boost::rational<int>)), 1, rdb::RATIONAL);
  rdb::payload p(desc);

  p.setItem(0, boost::rational<int>(3, 4));
  ASSERT_TRUE(p.getItem(0).has_value());  // znacznik NULL mowi "wartosc jest"...

  std::ranges::fill(p.span(), 0);  // ...a bajty sa wyzerowane

  EXPECT_FALSE(p.getItem(0).has_value());
  EXPECT_FALSE(p.getItemVT(0).has_value());
}

// Znacznik NULL jest jeden na pole, wiec uszkodzony element tablicy widac dopiero przy odczycie elementu. Do
// 0.1.16 taki element konczyl proces asercja, a uszkodzony pierwszy dawal `null` za cala tablice (#707).
TEST(payload, operator_ostream_prints_null_for_each_broken_rational_element) {
  // covers: payload.payload.8~3
  const auto printed = [](const std::vector<std::int32_t> &raw) {
    rdb::payload p(rdb::Descriptor("r", 8, 3, rdb::RATIONAL) + rdb::Descriptor("k", 4, 1, rdb::INTEGER));
    std::memcpy(p.span().data(), raw.data(), raw.size() * sizeof(std::int32_t));
    std::ostringstream out;
    out << rdb::singleLineFormat << p;
    return out.str();
  };

  EXPECT_EQ(printed({1, 2, 3, 4, 5, 6, 7}), "{ r:1/2 3/4 5/6 k:7 }");
  EXPECT_EQ(printed({1, 2, 3, 0, 5, 6, 7}), "{ r:1/2 null 5/6 k:7 }");
  EXPECT_EQ(printed({1, 0, 3, 4, 5, -6, 7}), "{ r:null 3/4 null k:7 }");

  rdb::payload whole(rdb::Descriptor("r", 8, 3, rdb::RATIONAL));
  whole.setNullBitset({true});
  std::ostringstream out;
  out << rdb::singleLineFormat << whole;
  EXPECT_EQ(out.str(), "{ r:null }") << "NULL calego pola to nadal jeden wpis";
}

// Mianownik niedodatni nie jest w formacie zapisu (patrz test wyzej: zapis normalizuje), wiec
// oznacza rekord uszkodzony. Dwie z tych par zalamuja sam konstruktor boost::rational, a nie tylko
// niezmiennik klasy - dlatego strazy nie da sie zawezic do samego zera.
TEST(payload, rational_field_with_non_positive_denominator_reads_as_null) {
  // covers: payload.payload.3~1
  auto desc = rdb::Descriptor("ratio", static_cast<int>(sizeof(boost::rational<int>)), 1, rdb::RATIONAL);
  rdb::payload p(desc);

  const auto readBack = [&p](int32_t numerator, int32_t denominator) {
    p.setItem(0, boost::rational<int>(1, 2));  // znacznik NULL na "wartosc jest"
    std::memcpy(p.span().data(), &numerator, sizeof(numerator));
    std::memcpy(p.span().data() + sizeof(numerator), &denominator, sizeof(denominator));
    return p.getItemVT(0);
  };

  EXPECT_FALSE(readBack(0, 0).has_value());                                     // wyzerowany rekord
  EXPECT_FALSE(readBack(1, 0).has_value());                                     // bad_rational: zerowy mianownik
  EXPECT_FALSE(readBack(1, std::numeric_limits<int32_t>::min()).has_value());   // bad_rational: singularny mianownik
  EXPECT_FALSE(readBack(std::numeric_limits<int32_t>::min(), -1).has_value());  // INT_MIN / -1 w gcd Boosta
  EXPECT_FALSE(readBack(1, -2).has_value());                                    // znak poza liczbikiem - poza formatem

  const auto valid = readBack(-8, 3);  // postac zgodna z formatem czyta sie bez zmian
  ASSERT_TRUE(valid.has_value());
  EXPECT_EQ(std::get<boost::rational<int>>(*valid), boost::rational<int>(-8, 3));
}

// NOLINTEND(bugprone-unchecked-optional-access,modernize-avoid-c-arrays)

// Przypisanie miedzy dwoma ZGODNYMI zapisami tego samego rekordu: `INTEGER[3]` i trzy pola
// `INTEGER`. Bajty ida wprost, bo uklad jest ten sam; znaczniki NULL wymagaja odwzorowania,
// bo sa per WPIS deskryptora - jeden bit po stronie tablicy, trzy po stronie skalarow.
TEST(payload, assign_between_array_and_scalar_record_forms) {
  // covers: payload.payload.2~1
  const rdb::Descriptor arrayForm("cells", 4, 3, rdb::INTEGER);
  const auto scalarForm{rdb::Descriptor("c0", 4, 1, rdb::INTEGER) +  //
                        rdb::Descriptor("c1", 4, 1, rdb::INTEGER) +  //
                        rdb::Descriptor("c2", 4, 1, rdb::INTEGER)};

  rdb::payload source(arrayForm);
  source.setItemVT(0, rdb::descFldVT{11});
  source.setItemVT(1, rdb::descFldVT{12});
  source.setItemVT(2, rdb::descFldVT{13});

  rdb::payload target(scalarForm);
  target = source;

  EXPECT_EQ(std::get<int>(target.getItemVT(0).value()), 11);
  EXPECT_EQ(std::get<int>(target.getItemVT(1).value()), 12);
  EXPECT_EQ(std::get<int>(target.getItemVT(2).value()), 13);

  // Droga powrotna: trzy pola skalarne wracaja do jednego pola tablicowego.
  rdb::payload back(arrayForm);
  back = target;
  EXPECT_EQ(std::get<int>(back.getItemVT(0).value()), 11);
  EXPECT_EQ(std::get<int>(back.getItemVT(2).value()), 13);
}

// Pole tablicowe niesie JEDEN bit NULL na wszystkie elementy, wiec zwiniecie trzech pol
// skalarnych musi je scalic: NULL na dowolnym elemencie oznacza NULL calego pola. Rozwiniecie
// idzie w druga strone - jeden bit rozklada sie na wszystkie sloty.
TEST(payload, null_flags_survive_the_change_of_record_form) {
  // covers: payload.payload.10~1
  const rdb::Descriptor arrayForm("cells", 4, 3, rdb::INTEGER);
  const auto scalarForm{rdb::Descriptor("c0", 4, 1, rdb::INTEGER) +  //
                        rdb::Descriptor("c1", 4, 1, rdb::INTEGER) +  //
                        rdb::Descriptor("c2", 4, 1, rdb::INTEGER)};

  rdb::payload partiallyNull(scalarForm);
  partiallyNull.setItemVT(0, rdb::descFldVT{11});
  partiallyNull.setItemVT(1, std::nullopt);
  partiallyNull.setItemVT(2, rdb::descFldVT{13});

  rdb::payload collapsed(arrayForm);
  collapsed = partiallyNull;
  EXPECT_FALSE(collapsed.getItemVT(0).has_value());
  EXPECT_FALSE(collapsed.getItemVT(2).has_value());

  rdb::payload allSet(arrayForm);
  allSet.setItemVT(0, rdb::descFldVT{7});
  rdb::payload expanded(scalarForm);
  expanded = allSet;
  EXPECT_TRUE(expanded.getItemVT(0).has_value());
  EXPECT_TRUE(expanded.getItemVT(2).has_value());
}

// Przenoszenie do celu o PUSTYM deskryptorze przejmuje caly stan - to ta sama sciezka, ktora
// przypisanie kopiujace realizuje przez operator=(const Descriptor&), tylko bez kopii. Zrodlo
// zostaje odpowiednikiem obiektu z konstruktora domyslnego, wiec nadaje sie do ponownego uzycia.
TEST(payload, move_assignment_into_empty_target_takes_over_the_record) {
  // covers: payload.payload.11~1
  const auto form{rdb::Descriptor("c0", 4, 1, rdb::INTEGER) +  //
                  rdb::Descriptor("c1", 4, 1, rdb::INTEGER)};

  rdb::payload source(form);
  source.setItemVT(0, rdb::descFldVT{11});
  source.setItemVT(1, std::nullopt);

  rdb::payload target;  // konstruktor domyslny: deskryptor pusty, gotowy do przypisania
  target = std::move(source);

  ASSERT_EQ(target.descriptor.size(), 2U);
  EXPECT_EQ(std::get<int>(target.getItemVT(0).value()), 11);
  EXPECT_FALSE(target.getItemVT(1).has_value());

  EXPECT_TRUE(source.descriptor.empty());
  EXPECT_TRUE(source.span().empty());

  source = target;  // pusty deskryptor przejmuje ksztalt, jak po konstruktorze domyslnym
  EXPECT_EQ(std::get<int>(source.getItemVT(0).value()), 11);
}

// Przenoszenie miedzy ZGODNYMI zapisami tego samego rekordu (`INTEGER[3]` i trzy `INTEGER`)
// zachowuje deskryptor CELU razem z nazwami pol - inaczej niz domyslna semantyka przenoszenia.
// Znaczniki NULL ida przez przecelowanie, bo sa per WPIS deskryptora.
TEST(payload, move_assignment_between_compatible_record_forms_keeps_target_shape) {
  // covers: payload.payload.11~1
  const rdb::Descriptor arrayForm("cells", 4, 3, rdb::INTEGER);
  const auto scalarForm{rdb::Descriptor("c0", 4, 1, rdb::INTEGER) +  //
                        rdb::Descriptor("c1", 4, 1, rdb::INTEGER) +  //
                        rdb::Descriptor("c2", 4, 1, rdb::INTEGER)};

  rdb::payload source(scalarForm);
  source.setItemVT(0, rdb::descFldVT{11});
  source.setItemVT(1, rdb::descFldVT{12});
  source.setItemVT(2, rdb::descFldVT{13});

  rdb::payload target(arrayForm);
  target = std::move(source);

  ASSERT_EQ(target.descriptor.size(), 1U);
  EXPECT_EQ(target.descriptor[0].rname, "cells");
  EXPECT_EQ(std::get<int>(target.getItemVT(0).value()), 11);
  EXPECT_EQ(std::get<int>(target.getItemVT(2).value()), 13);

  // Cel z ksztaltem nie kradnie NICZEGO - zrodlo zostaje nietkniete i czytelne. Kradziez
  // bufora byla by tu bledem (cel moze byc szerszy), a czesciowa - bitsetu bez bufora -
  // zostawilaby obiekt, w ktorym deskryptor obiecuje wpisy, a bitset ich nie ma.
  EXPECT_EQ(source.descriptor.size(), 3U);
  EXPECT_EQ(std::get<int>(source.getItemVT(1).value()), 12);

  // Pole tablicowe niesie JEDEN bit NULL na wszystkie elementy, wiec zwiniecie trzech
  // wpisow skalarnych musi je scalic - tak samo jak przy przypisaniu kopiujacym.
  rdb::payload partiallyNull(scalarForm);
  partiallyNull.setItemVT(0, rdb::descFldVT{11});
  partiallyNull.setItemVT(1, std::nullopt);
  partiallyNull.setItemVT(2, rdb::descFldVT{13});

  rdb::payload collapsed(arrayForm);
  collapsed = std::move(partiallyNull);
  EXPECT_FALSE(collapsed.getItemVT(0).has_value());
  EXPECT_FALSE(collapsed.getItemVT(2).has_value());
}

// Konstruktor przenoszacy: stan idzie do nowego obiektu, zrodlo zostaje puste i uzywalne.
TEST(payload, move_construction_leaves_a_reusable_source) {
  // covers: payload.payload.11~1
  const auto form{rdb::Descriptor("c0", 4, 1, rdb::INTEGER) +  //
                  rdb::Descriptor("c1", 4, 1, rdb::INTEGER)};

  rdb::payload source(form);
  source.setItemVT(0, rdb::descFldVT{7});
  source.setItemVT(1, rdb::descFldVT{8});

  const rdb::payload moved(std::move(source));
  ASSERT_EQ(moved.descriptor.size(), 2U);
  EXPECT_EQ(std::get<int>(moved.getItemVT(0).value()), 7);
  EXPECT_EQ(std::get<int>(moved.getItemVT(1).value()), 8);

  EXPECT_TRUE(source.descriptor.empty());
  EXPECT_TRUE(source.span().empty());

  source = moved;
  EXPECT_EQ(std::get<int>(source.getItemVT(1).value()), 8);
}

// Suma wpisana wprost w slot wejscia (payload::assignConcatenation, wezel `A+B` w
// dataModel::constructInputPayload) musi dac to samo co dotychczasowe `cel = lhs + rhs`: te same
// bajty i te same znaczniki NULL. Skladniki maja pola konfiguracyjne (suma je pomija, takze
// w srodku rekordu), pole tablicowe, napis i rozne typy liczbowe. Dwa takty na tych samych
// obiektach - w drugim zmieniaja sie wartosci i znaczniki NULL, wiec po pierwszym nic nie moze zostac.
TEST(payload, assign_concatenation_matches_sum_assignment) {
  // covers: payload.payload.12~1
  const auto lhsForm{rdb::Descriptor("ref", 0, 0, rdb::REF) +         //
                     rdb::Descriptor("name", 1, 8, rdb::STRING) +     //
                     rdb::Descriptor("cells", 4, 3, rdb::INTEGER) +   //
                     rdb::Descriptor("ret", 2, 10, rdb::RETENTION) +  //
                     rdb::Descriptor("d", 8, 1, rdb::DOUBLE)};
  const auto rhsForm{rdb::Descriptor("b", 1, 1, rdb::BYTE) +      //
                     rdb::Descriptor("q", 4, 1, rdb::INTEGER) +   //
                     rdb::Descriptor("r", 8, 1, rdb::RATIONAL) +  //
                     rdb::Descriptor("mem", 1, 1, rdb::RETMEMORY)};

  rdb::Descriptor sumForm(lhsForm);
  sumForm += rhsForm;
  sumForm.removeConfigurationFields();

  rdb::payload lhs(lhsForm);
  rdb::payload rhs(rhsForm);
  rdb::payload expected(sumForm);
  rdb::payload actual(sumForm);

  // Takt 1: NULL na napisie i na wymiernej.
  lhs.setItemVT(0, std::nullopt);
  lhs.setItemVT(1, rdb::descFldVT{1});
  lhs.setItemVT(2, rdb::descFldVT{2});
  lhs.setItemVT(3, rdb::descFldVT{3});
  lhs.setItemVT(4, rdb::descFldVT{4.5});
  rhs.setItemVT(0, rdb::descFldVT{static_cast<uint8_t>(7)});
  rhs.setItemVT(1, rdb::descFldVT{-9});
  rhs.setItemVT(2, std::nullopt);

  expected = lhs + rhs;
  actual.assignConcatenation(lhs, rhs);
  EXPECT_TRUE(std::ranges::equal(actual.span(), expected.span()));
  EXPECT_EQ(actual.getNullBitset(), expected.getNullBitset());
  EXPECT_EQ(actual.getNullBitset().size(), sumForm.size());

  // Takt 2: znaczniki NULL zamienione miejscami, inne wartosci, NULL na polu tablicowym.
  lhs.setItemVT(0, rdb::descFldVT{std::string("abcdefgh")});
  lhs.setItemVT(1, std::nullopt);
  lhs.setItemVT(4, std::nullopt);
  rhs.setItemVT(0, std::nullopt);
  rhs.setItemVT(1, rdb::descFldVT{12345});
  rhs.setItemVT(2, rdb::descFldVT{boost::rational<int>(3, 4)});

  expected = lhs + rhs;
  actual.assignConcatenation(lhs, rhs);
  EXPECT_TRUE(std::ranges::equal(actual.span(), expected.span()));
  EXPECT_EQ(actual.getNullBitset(), expected.getNullBitset());

  EXPECT_EQ(std::get<std::string>(actual.getItemVT(0).value()), "abcdefgh");
  EXPECT_FALSE(actual.getItemVT(1).has_value());
  EXPECT_FALSE(actual.getItemVT(4).has_value());
  EXPECT_FALSE(actual.getItemVT(5).has_value());
  EXPECT_EQ(std::get<int>(actual.getItemVT(6).value()), 12345);
  EXPECT_EQ(std::get<boost::rational<int>>(actual.getItemVT(7).value()), boost::rational<int>(3, 4));
}
