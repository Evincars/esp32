/* Built-in plain-language knowledge for the flight radar info screens:
   aircraft types (ICAO Doc 8643 designators most often seen over Europe),
   ADS-B categories, registration prefixes, squawk codes and satellites.
   ASCII only: the display fonts have no accented letters. */

#include <cctype>
#include <cstdio>
#include <cstring>
#include <strings.h>

#include "acinfo.h"

/* ---------------- classes ---------------- */

static const char *const CLASS_NAME[ACC_N] = {
    "Aircraft",
    "Narrow-body airliner",
    "Wide-body airliner",
    "Regional jet",
    "Turboprop airliner",
    "Business jet",
    "Utility turboprop",
    "Light aircraft",
    "Helicopter",
    "Military jet",
    "Military / government",
    "Freighter",
    "Glider / sport",
};

static const char *const CLASS_TEXT[ACC_N] = {
    "An aircraft this radar has no description for yet. The type code is the ICAO designator the pilot files in "
    "the flight plan.",
    "A passenger jet with one aisle down the middle (usually 3 + 3 seats a row, 120-240 seats). These fly most "
    "trips inside Europe - holiday, low-cost and business routes of 1 to 5 hours - cruising at 10-12 km.",
    "A big long-haul jet with two aisles (often 3 + 3 + 3 seats, 250-500 passengers). Over Central Europe it is "
    "usually crossing at 10-13 km between Western Europe and Asia, the Middle East or America.",
    "A smaller jet airliner (about 50-120 seats) for shorter routes and smaller airports, often flown by a "
    "partner airline on behalf of a big one.",
    "An airliner with propellers turned by turbine engines. Slower than a jet but cheaper on short hops of up to "
    "about an hour; it flies lower (5-8 km), 40-80 seats.",
    "A private jet for a few up to about 19 passengers - companies, charter and air-taxi operators, wealthy "
    "owners. They often fly higher than airliners, up to 13-15 km.",
    "A small turboprop for 4-12 people: air taxi, skydiving, medical and private flights, short or unpaved "
    "runways.",
    "A small piston-engine plane with 2-6 seats: flying schools, sightseeing and private trips. Usually low "
    "(below 3 km) and slow (150-300 km/h).",
    "Rotorcraft: air ambulance, police, news, offshore and private flights. They fly low and can hover; "
    "receivers on the ground often lose them below a few hundred metres.",
    "A fighter or jet trainer of an air force. Usually without a public route; jets train in reserved areas "
    "and may fly fast and low.",
    "An air force or government aircraft: transport, air-to-air tanker, radar surveillance or VIP transport.",
    "A cargo-only aircraft, no passengers. Parcel companies (DHL, FedEx, UPS) mostly fly at night between "
    "their hubs.",
    "A glider, ultralight, balloon or other sport aircraft, flying for fun - mostly on sunny weekends.",
};

const char *actype_class_name(int cls) { return CLASS_NAME[cls >= 0 && cls < ACC_N ? cls : 0]; }
const char *actype_class_text(int cls) { return CLASS_TEXT[cls >= 0 && cls < ACC_N ? cls : 0]; }

/* ---------------- types ---------------- */

#define N ACC_NARROW
#define W ACC_WIDE
#define R ACC_REGIONAL
#define TP ACC_TURBOPROP
#define BJ ACC_BIZJET
#define UT ACC_UTILITY
#define L ACC_LIGHT
#define H ACC_HELI
#define MJ ACC_MIL_JET
#define MT ACC_MIL_TRANSPORT
#define C ACC_CARGO
#define SP ACC_SPORT

static const ac_type_t TYPES[] = {
    /* Airbus */
    {"A318", "Airbus A318", N, "The smallest member of the A320 family (about 110 seats)."},
    {"A319", "Airbus A319", N, "A shortened A320 with about 140 seats."},
    {"A320", "Airbus A320", N, "150-180 seats. With the Boeing 737 the most common airliner in Europe."},
    {"A321", "Airbus A321", N, "The stretched A320: 190-220 seats."},
    {"A19N", "Airbus A319neo", N, "neo = \"new engine option\": newer engines, about 15 % less fuel and noise."},
    {"A20N", "Airbus A320neo", N,
     "neo = \"new engine option\": the A320 with new, larger engines - about 15-20 % less fuel and much quieter. "
     "165-194 seats."},
    {"A21N", "Airbus A321neo", N,
     "neo = \"new engine option\". The longest A320-family jet, up to 244 seats; the LR/XLR versions even cross "
     "the Atlantic."},
    {"BCS1", "Airbus A220-100", N, "Designed by Bombardier as the CSeries; about 110-130 seats, very quiet."},
    {"BCS3", "Airbus A220-300", N, "The former Bombardier CS300: about 130-160 seats (airBaltic, Swiss)."},
    {"A306", "Airbus A300-600", W, "The first Airbus (1974). Today mostly a freighter (UPS, FedEx, DHL)."},
    {"A310", "Airbus A310", W, "A shortened A300 from the 1980s; few still fly."},
    {"A332", "Airbus A330-200", W, "Twin-engine long-haul jet, about 250 seats."},
    {"A333", "Airbus A330-300", W, "Twin-engine long-haul jet, about 300 seats."},
    {"A338", "Airbus A330-800", W, "A330neo: new engines and wings."},
    {"A339", "Airbus A330-900", W, "A330neo: new engines and wings, about 290 seats."},
    {"A342", "Airbus A340-200", W, "Four-engine long-haul jet."},
    {"A343", "Airbus A340-300", W, "Four-engine long-haul jet, now being retired."},
    {"A345", "Airbus A340-500", W, "Four-engine ultra-long-haul jet."},
    {"A346", "Airbus A340-600", W, "The longest A340 (75 m), four engines."},
    {"A359", "Airbus A350-900", W, "A modern carbon-fibre long-haul jet with 300-350 seats."},
    {"A35K", "Airbus A350-1000", W, "The largest A350: 350-410 seats."},
    {"A388", "Airbus A380", W,
     "The largest passenger airliner: two full-length decks, four engines, up to 853 seats (usually about 500)."},
    {"A3ST", "Airbus Beluga", C, "Whale-shaped transporter carrying Airbus aircraft parts between factories."},
    {"A337", "Airbus BelugaXL", C, "Whale-shaped transporter of Airbus wings and fuselage sections."},
    {"A400", "Airbus A400M Atlas", MT, "Four-engine military transport with turboprops (propellers)."},
    {"A124", "Antonov An-124 Ruslan", C, "One of the largest cargo aircraft ever built."},
    {"AN12", "Antonov An-12", C, "Soviet-era four-engine turboprop freighter."},
    {"AN26", "Antonov An-26", C, "Soviet-era twin turboprop transport."},
    {"AN2", "Antonov An-2", L, "A huge single-engine biplane from 1947, used for skydiving and crop dusting."},
    /* Boeing */
    {"B712", "Boeing 717", N, "A small twin-jet with engines at the tail (ex McDonnell Douglas MD-95)."},
    {"B733", "Boeing 737-300", N, "Classic 737 from the 1980s."},
    {"B734", "Boeing 737-400", N, "Classic 737, now mostly freighters."},
    {"B735", "Boeing 737-500", N, "The shortest classic 737."},
    {"B736", "Boeing 737-600", N, "The smallest 737 Next Generation."},
    {"B737", "Boeing 737-700", N, "737 Next Generation with about 140 seats."},
    {"B738", "Boeing 737-800", N,
     "The most common 737 Next Generation: 162-189 seats. Ryanair's long-time workhorse."},
    {"B739", "Boeing 737-900", N, "The longest 737 Next Generation."},
    {"B37M", "Boeing 737 MAX 7", N, "The smallest 737 MAX."},
    {"B38M", "Boeing 737 MAX 8", N,
     "The newest 737 generation with bigger, quieter engines. Ryanair flies a 197-seat version (\"MAX 8-200\")."},
    {"B39M", "Boeing 737 MAX 9", N, "A stretched 737 MAX."},
    {"B3XM", "Boeing 737 MAX 10", N, "The longest 737 ever."},
    {"B752", "Boeing 757-200", N, "A long, powerful narrow-body; today often a freighter (DHL)."},
    {"B753", "Boeing 757-300", N, "The longest single-aisle twin-jet ever built."},
    {"B762", "Boeing 767-200", W, "Early twin-aisle twin-jet; now mostly freighters."},
    {"B763", "Boeing 767-300", W, "Twin-aisle jet; many now fly as freighters (UPS, Amazon, DHL)."},
    {"B764", "Boeing 767-400", W, "The longest 767."},
    {"B772", "Boeing 777-200", W, "Big twin-engine long-haul jet."},
    {"B77L", "Boeing 777-200LR / 777F", W, "Long-range 777; the code also covers the 777 Freighter."},
    {"B773", "Boeing 777-300", W, "Stretched 777."},
    {"B77W", "Boeing 777-300ER", W,
     "350-400 seats. Its engines are as wide as a 737's body; it was the biggest twin-jet for years."},
    {"B778", "Boeing 777-8", W, "777X: the newest 777 with folding wing tips."},
    {"B779", "Boeing 777-9", W, "777X: the longest airliner (77 m) with folding wing tips."},
    {"B788", "Boeing 787-8 Dreamliner", W,
     "Carbon-fibre body: bigger windows, higher cabin humidity, 20 % less fuel than older jets."},
    {"B789", "Boeing 787-9 Dreamliner", W, "The most common Dreamliner, about 290 seats."},
    {"B78X", "Boeing 787-10 Dreamliner", W, "The longest Dreamliner."},
    {"B744", "Boeing 747-400", W,
     "The \"Jumbo Jet\": four engines and the hump of the upper deck. Today mostly flies cargo."},
    {"B748", "Boeing 747-8", W, "The last and longest 747 (76 m). Lufthansa flies the passenger version."},
    {"MD11", "McDonnell Douglas MD-11", C, "Three engines, one in the tail. Only freighters are left."},
    {"MD82", "McDonnell Douglas MD-82", N, "Twin-jet with the engines at the tail."},
    {"MD83", "McDonnell Douglas MD-83", N, "Twin-jet with the engines at the tail."},
    {"MD88", "McDonnell Douglas MD-88", N, "Twin-jet with the engines at the tail."},
    {"B461", "BAe 146-100", R, "Four small engines, high wing - built for short city airports."},
    {"B462", "BAe 146-200", R, "Four small engines, high wing."},
    {"B463", "BAe 146-300", R, "Four small engines, high wing."},
    {"RJ85", "Avro RJ85", R, "Updated BAe 146 with four engines."},
    {"RJ1H", "Avro RJ100", R, "Updated BAe 146 with four engines."},
    /* Embraer */
    {"E135", "Embraer ERJ-135", R, "Small 37-seat regional jet."},
    {"E145", "Embraer ERJ-145", R, "50-seat regional jet with engines at the tail."},
    {"E170", "Embraer E170", R, "About 70-80 seats."},
    {"E75L", "Embraer E175", R, "About 80 seats."},
    {"E75S", "Embraer E175", R, "About 80 seats."},
    {"E190", "Embraer E190", R, "About 100 seats - between a regional jet and an A320."},
    {"E195", "Embraer E195", R, "About 120 seats."},
    {"E290", "Embraer E190-E2", R, "The new-generation E-Jet: new wings and geared engines."},
    {"E295", "Embraer E195-E2", R, "The largest new-generation E-Jet, 120-146 seats, very efficient."},
    {"E50P", "Embraer Phenom 100", BJ, "Light business jet for 4-6 passengers."},
    {"E55P", "Embraer Phenom 300", BJ, "For years the world's best-selling light business jet."},
    {"E545", "Embraer Praetor 500", BJ, "Mid-size business jet (also Legacy 450)."},
    {"E550", "Embraer Praetor 600", BJ, "Super mid-size business jet (also Legacy 500)."},
    {"E35L", "Embraer Legacy 600", BJ, "Business jet built from the ERJ-135 airliner."},
    /* Bombardier / Canadair */
    {"CRJ1", "Bombardier CRJ100", R, "50-seat regional jet."},
    {"CRJ2", "Bombardier CRJ200", R, "50-seat regional jet with the engines at the tail."},
    {"CRJ7", "Bombardier CRJ700", R, "About 70 seats."},
    {"CRJ9", "Bombardier CRJ900", R, "About 90 seats (e.g. Lufthansa CityLine)."},
    {"CRJX", "Bombardier CRJ1000", R, "About 100 seats, the longest CRJ."},
    {"CL30", "Bombardier Challenger 300", BJ, "Super mid-size business jet."},
    {"CL35", "Bombardier Challenger 350", BJ, "One of the most popular super mid-size business jets."},
    {"CL60", "Bombardier Challenger 600", BJ, "Large-cabin business jet (600-650 series)."},
    {"GLEX", "Bombardier Global Express", BJ, "Long-range business jet, about 11 000 km non-stop."},
    {"GL5T", "Bombardier Global 5000", BJ, "Long-range business jet (also Global 5500)."},
    {"GL7T", "Bombardier Global 7500", BJ, "One of the largest and longest-range business jets (14 000 km)."},
    {"LJ35", "Learjet 35", BJ, "Classic small business jet, also used for air ambulance."},
    {"LJ45", "Learjet 45", BJ, "Light business jet."},
    {"LJ60", "Learjet 60", BJ, "Mid-size business jet."},
    {"LJ75", "Learjet 75", BJ, "Light business jet."},
    /* turboprop airliners */
    {"AT43", "ATR 42-300", TP, "About 48 seats, high wing."},
    {"AT45", "ATR 42-500", TP, "About 48 seats, high wing."},
    {"AT46", "ATR 42-600", TP, "About 48 seats; can use very short runways (\"S\" version)."},
    {"AT72", "ATR 72", TP, "About 70 seats, high wing, two turboprops."},
    {"AT75", "ATR 72-500", TP, "About 70 seats, high wing."},
    {"AT76", "ATR 72-600", TP, "About 70 seats - the most common regional turboprop in Europe."},
    {"DH8A", "De Havilland Dash 8-100", TP, "Regional turboprop, about 37 seats."},
    {"DH8B", "De Havilland Dash 8-200", TP, "Regional turboprop, about 37 seats."},
    {"DH8C", "De Havilland Dash 8-300", TP, "Regional turboprop, about 50 seats."},
    {"DH8D", "De Havilland Dash 8-400", TP, "\"Q400\": a fast turboprop (up to 670 km/h), about 80 seats."},
    {"SF34", "Saab 340", TP, "Small Swedish turboprop, about 34 seats."},
    {"SB20", "Saab 2000", TP, "One of the fastest turboprop airliners."},
    {"D328", "Dornier 328", TP, "Regional turboprop, about 32 seats."},
    {"J328", "Dornier 328JET", R, "The Dornier 328 with jet engines."},
    {"F50", "Fokker 50", TP, "Dutch regional turboprop."},
    {"F70", "Fokker 70", R, "Dutch regional jet, engines at the tail."},
    {"F100", "Fokker 100", R, "Dutch 100-seat jet, engines at the tail."},
    {"L410", "Let L-410 Turbolet", TP,
     "Built in Kunovice, Czech Republic: 19 seats, flies from grass and gravel strips all over the world."},
    {"SU95", "Sukhoi Superjet 100", R, "Russian regional jet."},
    {"C919", "COMAC C919", N, "China's first modern narrow-body airliner."},
    /* business jets */
    {"C510", "Cessna Citation Mustang", BJ, "Very light jet for 4-5 passengers."},
    {"C525", "Cessna CitationJet CJ1", BJ, "Light business jet, often flown by its owner."},
    {"C25A", "Cessna Citation CJ2", BJ, "Light business jet."},
    {"C25B", "Cessna Citation CJ3", BJ, "Light business jet, popular for air taxi."},
    {"C25C", "Cessna Citation CJ4", BJ, "Light business jet."},
    {"C25M", "Cessna Citation M2", BJ, "Light business jet."},
    {"C550", "Cessna Citation II", BJ, "Classic light business jet (also Bravo)."},
    {"C560", "Cessna Citation V", BJ, "Light business jet (Ultra, Encore)."},
    {"C56X", "Cessna Citation Excel", BJ, "Mid-size business jet, popular with air-taxi and medical operators."},
    {"C650", "Cessna Citation III", BJ, "Mid-size business jet (VI, VII)."},
    {"C680", "Cessna Citation Sovereign", BJ, "Mid-size business jet."},
    {"C68A", "Cessna Citation Latitude", BJ, "Mid-size jet with a flat-floor cabin."},
    {"C700", "Cessna Citation Longitude", BJ, "Super mid-size business jet."},
    {"C750", "Cessna Citation X", BJ, "One of the fastest civil jets, Mach 0.935."},
    {"F2TH", "Dassault Falcon 2000", BJ, "French large-cabin business jet."},
    {"F900", "Dassault Falcon 900", BJ, "Three-engine French business jet."},
    {"FA50", "Dassault Falcon 50", BJ, "Three-engine French business jet."},
    {"FA6X", "Dassault Falcon 6X", BJ, "Large-cabin business jet."},
    {"FA7X", "Dassault Falcon 7X", BJ, "Three-engine long-range business jet."},
    {"FA8X", "Dassault Falcon 8X", BJ, "Three-engine long-range business jet."},
    {"GLF4", "Gulfstream IV", BJ, "Large business jet (G300, G400)."},
    {"GLF5", "Gulfstream V", BJ, "Long-range business jet (G500, G550)."},
    {"GLF6", "Gulfstream G650", BJ, "Long-range business jet: 13 000 km at up to Mach 0.925."},
    {"GA5C", "Gulfstream G500", BJ, "Large-cabin business jet."},
    {"GA6C", "Gulfstream G600", BJ, "Large-cabin long-range business jet."},
    {"GA7C", "Gulfstream G700", BJ, "Gulfstream's largest-cabin business jet."},
    {"G280", "Gulfstream G280", BJ, "Super mid-size business jet."},
    {"H25B", "Hawker 800", BJ, "Mid-size British-designed business jet."},
    {"BE40", "Beechjet 400", BJ, "Light business jet (Hawker 400)."},
    {"PRM1", "Beechcraft Premier I", BJ, "Light business jet with a composite body."},
    {"HDJT", "HondaJet", BJ, "Light jet with its engines mounted on top of the wings."},
    {"PC24", "Pilatus PC-24", BJ, "Swiss business jet that can use short gravel runways."},
    {"SF50", "Cirrus Vision Jet", BJ, "Single-engine personal jet with a parachute for the whole aircraft."},
    {"EA50", "Eclipse 500", BJ, "Very light twin jet."},
    /* utility turboprops */
    {"PC12", "Pilatus PC-12", UT, "Swiss single turboprop for up to 9 passengers, very common in Europe."},
    {"PC6T", "Pilatus PC-6 Porter", UT, "Short take-off utility plane, a skydiving favourite."},
    {"B350", "Beechcraft King Air 350", UT, "Twin turboprop for 8-11 passengers."},
    {"BE20", "Beechcraft King Air 200", UT, "Twin turboprop, also for air ambulance and survey."},
    {"BE9L", "Beechcraft King Air 90", UT, "Smaller twin turboprop."},
    {"TBM7", "Daher TBM 700", UT, "Fast single turboprop (about 550 km/h)."},
    {"TBM8", "Daher TBM 850", UT, "Fast single turboprop (about 590 km/h)."},
    {"TBM9", "Daher TBM 900", UT, "Fast single turboprop (TBM 910-960, about 600 km/h)."},
    {"C208", "Cessna 208 Caravan", UT, "Single turboprop workhorse: skydiving, cargo, floatplanes."},
    {"P180", "Piaggio P.180 Avanti", UT, "Italian twin turboprop with propellers behind the wings."},
    {"DHC6", "DHC-6 Twin Otter", UT, "Rugged twin turboprop for short strips, skis and floats."},
    {"BN2P", "Britten-Norman Islander", UT, "Small twin for island hops and skydiving."},
    /* light aircraft */
    {"C150", "Cessna 150", L, "Two-seat trainer."},
    {"C152", "Cessna 152", L, "Two-seat trainer - many pilots learned on one."},
    {"C172", "Cessna 172 Skyhawk", L, "Four seats; the most-produced aircraft in history (over 45 000)."},
    {"C182", "Cessna 182 Skylane", L, "Four seats, more power than a 172."},
    {"C206", "Cessna 206", L, "Six-seat utility plane, also for skydiving."},
    {"C210", "Cessna 210 Centurion", L, "Six seats, retractable undercarriage."},
    {"C310", "Cessna 310", L, "Twin-engine six-seater."},
    {"P28A", "Piper PA-28 Cherokee", L, "Four-seat low-wing trainer and touring plane (Warrior, Archer)."},
    {"P28R", "Piper PA-28R Arrow", L, "Four seats, retractable undercarriage."},
    {"P28B", "Piper PA-28 Dakota", L, "More powerful PA-28."},
    {"PA34", "Piper PA-34 Seneca", L, "Twin-engine six-seater."},
    {"PA44", "Piper PA-44 Seminole", L, "Twin-engine trainer."},
    {"PA46", "Piper PA-46 Malibu", L, "Pressurised six-seater (M350, M500, M600)."},
    {"PA31", "Piper PA-31 Navajo", L, "Twin-engine air-taxi plane."},
    {"PA18", "Piper PA-18 Super Cub", L, "Tail-wheel classic, tows gliders and banners."},
    {"DA40", "Diamond DA40", L, "Austrian four-seat composite trainer."},
    {"DA42", "Diamond DA42 Twin Star", L, "Austrian twin-engine trainer with diesel engines."},
    {"DA62", "Diamond DA62", L, "Seven-seat twin."},
    {"DV20", "Diamond DA20 Katana", L, "Two-seat composite trainer."},
    {"SR20", "Cirrus SR20", L, "Four seats, with a parachute for the whole aircraft."},
    {"SR22", "Cirrus SR22", L, "The best-selling modern four-seater - with a parachute for the whole plane."},
    {"S22T", "Cirrus SR22T", L, "Turbocharged SR22, with a whole-aircraft parachute."},
    {"M20P", "Mooney M20", L, "Fast four-seater."},
    {"BE36", "Beechcraft Bonanza", L, "Six-seat high-performance single."},
    {"BE58", "Beechcraft Baron", L, "Twin-engine six-seater."},
    /* helicopters */
    {"EC20", "Airbus H120", H, "Light single-engine helicopter (EC120)."},
    {"EC30", "Airbus H130", H, "Single-engine helicopter with a big cabin, sightseeing (EC130)."},
    {"EC35", "Airbus H135", H, "The typical air-ambulance helicopter in Czechia and Germany (EC135)."},
    {"EC45", "Airbus H145", H, "Twin-engine helicopter for rescue, police and the military (EC145)."},
    {"EC55", "Airbus H155", H, "Medium twin helicopter (EC155)."},
    {"EC75", "Airbus H175", H, "Super-medium helicopter for offshore flights."},
    {"EC25", "Airbus H225 Super Puma", H, "Heavy twin helicopter (offshore, search and rescue)."},
    {"AS50", "Airbus H125 Ecureuil", H, "Single-engine helicopter, the high-altitude champion (AS350)."},
    {"AS55", "Airbus AS355 Ecureuil 2", H, "Light twin-engine helicopter."},
    {"AS65", "Airbus AS365 Dauphin", H, "Medium twin helicopter."},
    {"A109", "Leonardo AW109", H, "Fast light twin helicopter."},
    {"A119", "Leonardo AW119 Koala", H, "Single-engine helicopter."},
    {"A139", "Leonardo AW139", H, "Medium twin helicopter: rescue, offshore, VIP."},
    {"A169", "Leonardo AW169", H, "Light twin helicopter."},
    {"A189", "Leonardo AW189", H, "Super-medium helicopter, search and rescue."},
    {"B06", "Bell 206 JetRanger", H, "Classic light helicopter."},
    {"B407", "Bell 407", H, "Single-engine light helicopter."},
    {"B412", "Bell 412", H, "Medium twin helicopter (police, rescue, military)."},
    {"B429", "Bell 429", H, "Light twin helicopter."},
    {"B505", "Bell 505 Jet Ranger X", H, "Light single helicopter."},
    {"R22", "Robinson R22", H, "Two-seat training helicopter."},
    {"R44", "Robinson R44", H, "Four seats - the most popular private helicopter."},
    {"R66", "Robinson R66", H, "Turbine five-seat helicopter."},
    {"S76", "Sikorsky S-76", H, "Medium twin helicopter, VIP and offshore."},
    {"S92", "Sikorsky S-92", H, "Heavy twin helicopter, search and rescue."},
    {"EH10", "Leonardo AW101", H, "Heavy three-engine helicopter."},
    {"MI8", "Mil Mi-8 / Mi-17", H, "Soviet-designed transport helicopter, the most-built twin-turbine helicopter."},
    {"MI24", "Mil Mi-24 / Mi-35", MT, "Attack helicopter that can also carry troops."},
    {"H60", "Sikorsky UH-60 Black Hawk", MT, "Military utility helicopter."},
    {"NH90", "NHIndustries NH90", MT, "Military transport helicopter."},
    {"H47", "Boeing CH-47 Chinook", MT, "Heavy transport helicopter with two rotors."},
    /* military */
    {"F16", "Lockheed Martin F-16", MJ, "Fighting Falcon: the most widespread Western fighter jet."},
    {"F35", "Lockheed Martin F-35", MJ, "Lightning II stealth fighter; the Czech Air Force will get 24."},
    {"F18", "Boeing F/A-18 Hornet", MJ, "Carrier-capable fighter."},
    {"F15", "Boeing F-15 Eagle", MJ, "Heavy air-superiority fighter."},
    {"F22", "Lockheed Martin F-22 Raptor", MJ, "US stealth fighter."},
    {"EUFI", "Eurofighter Typhoon", MJ, "European fighter (Germany, Austria, UK, Italy, Spain)."},
    {"GRIF", "Saab JAS 39 Gripen", MJ, "Swedish fighter; the Czech and Hungarian air forces fly it."},
    {"RFAL", "Dassault Rafale", MJ, "French fighter."},
    {"TOR", "Panavia Tornado", MJ, "Swing-wing strike jet."},
    {"A10", "Fairchild A-10 Thunderbolt II", MJ, "\"Warthog\" ground-attack jet."},
    {"L39", "Aero L-39 Albatros", MJ, "Czech-built jet trainer, flown all over the world."},
    {"L159", "Aero L-159 ALCA", MJ, "Czech light combat jet (Caslav air base)."},
    {"M346", "Leonardo M-346", MJ, "Advanced jet trainer."},
    {"HAWK", "BAe Hawk", MJ, "Jet trainer (Red Arrows)."},
    {"PC21", "Pilatus PC-21", MJ, "Military turboprop trainer."},
    {"PC7", "Pilatus PC-7", MJ, "Military turboprop trainer."},
    {"C130", "Lockheed C-130 Hercules", MT, "Four-engine turboprop military transport."},
    {"C30J", "Lockheed C-130J Super Hercules", MT, "Modern Hercules with six-blade propellers."},
    {"C17", "Boeing C-17 Globemaster III", MT,
     "Big military jet transport that can carry a tank; US Air Force flights use the callsign RCH (\"Reach\")."},
    {"C5M", "Lockheed C-5M Super Galaxy", MT, "One of the largest military aircraft."},
    {"K35R", "Boeing KC-135 Stratotanker", MT, "Air-to-air refuelling tanker."},
    {"E3TF", "Boeing E-3 Sentry (AWACS)", MT, "The rotating radar dome on top watches airspace hundreds of km away."},
    {"E3CF", "Boeing E-3 Sentry (AWACS)", MT, "The rotating radar dome on top watches airspace hundreds of km away."},
    {"P8", "Boeing P-8 Poseidon", MT, "Maritime patrol aircraft based on the 737."},
    {"R135", "Boeing RC-135", MT, "Electronic reconnaissance aircraft."},
    {"Q4", "Northrop Grumman RQ-4 Global Hawk", MT, "High-flying (about 18 km) surveillance drone."},
    {"C295", "Airbus C295", MT, "Twin turboprop transport; the Czech Air Force flies it (CASA C-295)."},
    {"CN35", "CASA CN-235", MT, "Twin turboprop transport."},
    {"C27J", "Leonardo C-27J Spartan", MT, "Twin turboprop transport."},
    {"IL76", "Ilyushin Il-76", C, "Four-engine heavy freighter."},
    /* sport */
    {"GLID", "Glider", SP, "No engine: it rides rising warm air (thermals) for hours."},
    {"ULAC", "Ultralight", SP, "Very light one- or two-seat aircraft."},
    {"BALL", "Balloon", SP, "Hot-air or gas balloon drifting with the wind."},
    {"GYRO", "Gyroplane", SP, "A free-spinning rotor gives lift, a propeller pushes it forward."},
};

#undef N
#undef W
#undef R
#undef TP
#undef BJ
#undef UT
#undef L
#undef H
#undef MJ
#undef MT
#undef C
#undef SP

const ac_type_t *actype_find(const char *code)
{
    if (!code || !code[0]) return nullptr;
    for (const ac_type_t &t : TYPES)
        if (!strcasecmp(t.code, code)) return &t;
    return nullptr;
}

void actype_wiki_title(const ac_type_t *t, char *out, size_t n)
{
    if (!n) return;
    out[0] = 0;
    if (!t) return;
    size_t k = 0;
    for (const char *p = t->name; *p && k + 1 < n; p++) {
        if (*p == '(' || (*p == ' ' && p[1] == '/')) break; /* "Airbus H120 / EC120" */
        out[k++] = *p == ' ' ? '_' : *p;
    }
    while (k && out[k - 1] == '_') k--;
    out[k] = 0;
}

/* ---------------- ADS-B category ---------------- */

const char *ac_category_text(const char *cat)
{
    static const struct {
        const char *c, *t;
    } CAT[] = {
        {"A1", "light, under 7 t"},
        {"A2", "small, 7-34 t"},
        {"A3", "large, 34-136 t"},
        {"A4", "large with strong wake (Boeing 757)"},
        {"A5", "heavy, over 136 t"},
        {"A6", "high performance (fast and agile)"},
        {"A7", "rotorcraft (helicopter)"},
        {"B1", "glider"},
        {"B2", "balloon or airship"},
        {"B3", "parachutist / skydiver"},
        {"B4", "ultralight or hang glider"},
        {"B6", "drone"},
        {"B7", "space vehicle"},
        {"C1", "airport emergency vehicle"},
        {"C2", "airport service vehicle"},
        {"C3", "ground obstacle"},
    };
    if (!cat || !cat[0]) return "";
    for (auto &c : CAT)
        if (!strcasecmp(c.c, cat)) return c.t;
    return "";
}

/* ---------------- registration prefixes ---------------- */

static const struct {
    const char *p, *country;
} REGS[] = {
    {"OK-", "Czech Republic"}, {"OM-", "Slovakia"}, {"D-", "Germany"}, {"OE-", "Austria"}, {"SP-", "Poland"},
    {"HA-", "Hungary"}, {"G-", "United Kingdom"}, {"F-", "France"}, {"EI-", "Ireland"}, {"9H-", "Malta"},
    {"HB-", "Switzerland"}, {"PH-", "Netherlands"}, {"OO-", "Belgium"}, {"LX-", "Luxembourg"}, {"OY-", "Denmark"},
    {"SE-", "Sweden"}, {"LN-", "Norway"}, {"OH-", "Finland"}, {"TF-", "Iceland"}, {"ES-", "Estonia"},
    {"YL-", "Latvia"}, {"LY-", "Lithuania"}, {"EC-", "Spain"}, {"CS-", "Portugal"}, {"I-", "Italy"},
    {"SX-", "Greece"}, {"TC-", "Turkey"}, {"YR-", "Romania"}, {"LZ-", "Bulgaria"}, {"9A-", "Croatia"},
    {"S5-", "Slovenia"}, {"YU-", "Serbia"}, {"E7-", "Bosnia and Herzegovina"}, {"Z3-", "North Macedonia"},
    {"ZA-", "Albania"}, {"4O-", "Montenegro"}, {"UR-", "Ukraine"}, {"EW-", "Belarus"}, {"ER-", "Moldova"},
    {"RA-", "Russia"}, {"5B-", "Cyprus"}, {"4X-", "Israel"}, {"A6-", "United Arab Emirates"}, {"A7-", "Qatar"},
    {"A9C-", "Bahrain"}, {"A4O-", "Oman"}, {"HZ-", "Saudi Arabia"}, {"9K-", "Kuwait"}, {"JY-", "Jordan"},
    {"OD-", "Lebanon"}, {"SU-", "Egypt"}, {"CN-", "Morocco"}, {"TS-", "Tunisia"}, {"7T-", "Algeria"},
    {"4L-", "Georgia"}, {"EK-", "Armenia"}, {"4K-", "Azerbaijan"}, {"UP-", "Kazakhstan"}, {"UK", "Uzbekistan"},
    {"EP-", "Iran"}, {"AP-", "Pakistan"}, {"VT-", "India"}, {"4R-", "Sri Lanka"}, {"S2-", "Bangladesh"},
    {"B-H", "Hong Kong"}, {"B-M", "Macau"}, {"B-", "China / Taiwan"}, {"JA", "Japan"}, {"HL", "South Korea"},
    {"9V-", "Singapore"}, {"9M-", "Malaysia"}, {"HS-", "Thailand"}, {"PK-", "Indonesia"}, {"RP-", "Philippines"},
    {"VN-", "Vietnam"}, {"VH-", "Australia"}, {"ZK-", "New Zealand"}, {"C-", "Canada"}, {"XA-", "Mexico"},
    {"XB-", "Mexico"}, {"XC-", "Mexico"}, {"PP-", "Brazil"}, {"PR-", "Brazil"}, {"PS-", "Brazil"},
    {"PT-", "Brazil"}, {"PU-", "Brazil"}, {"LV-", "Argentina"}, {"CC-", "Chile"}, {"HK-", "Colombia"},
    {"OB-", "Peru"}, {"ZS-", "South Africa"}, {"5Y-", "Kenya"}, {"ET-", "Ethiopia"}, {"5N-", "Nigeria"},
    {"M-", "Isle of Man"}, {"2-", "Guernsey"}, {"VP-B", "Bermuda"}, {"VQ-B", "Bermuda"},
    {"VP-C", "Cayman Islands"}, {"T7-", "San Marino"}, {"P4-", "Aruba"}, {"YI-", "Iraq"}, {"N", "United States"},
};

const char *ac_reg_country(const char *reg)
{
    if (!reg || !reg[0]) return "";
    const char *best = "";
    size_t best_len = 0;
    for (auto &r : REGS) {
        size_t n = strlen(r.p);
        if (n <= best_len || strncasecmp(reg, r.p, n) != 0) continue;
        /* dash-less prefixes (N12345, JA801A, HL7xxx, UK67xxx) must be followed by a digit */
        if (r.p[n - 1] != '-' && strchr(r.p, '-') == nullptr && !isdigit((unsigned char)reg[n])) continue;
        best = r.country;
        best_len = n;
    }
    return best;
}

/* ---------------- squawk ---------------- */

const char *ac_squawk_text(const char *sq)
{
    if (!sq || !sq[0]) return "No transponder code received.";
    if (!strcmp(sq, "7700")) return "7700 = EMERGENCY declared by the crew.";
    if (!strcmp(sq, "7600")) return "7600 = radio failure: the crew cannot talk to air traffic control.";
    if (!strcmp(sq, "7500")) return "7500 = unlawful interference (hijacking).";
    if (!strcmp(sq, "7000")) return "7000 = flying by sight (VFR) without air traffic control - usual in Europe.";
    if (!strcmp(sq, "1200")) return "1200 = flying by sight (VFR) - the usual code in the USA.";
    if (!strcmp(sq, "2000")) return "2000 = entering controlled airspace without an assigned code.";
    if (!strcmp(sq, "1000")) return "1000 = identified by Mode S, no individual code needed.";
    return "A code given by air traffic control so radar can tell this flight apart from others.";
}

/* ---------------- satellites ---------------- */

static const sat_info_t SATS[] = {
    {25544, "International_Space_Station",
     "The International Space Station: a crewed laboratory as long as a football field (109 m), built by the "
     "USA, Russia, Europe, Japan and Canada since 1998. Usually 7 people live aboard. It circles the Earth every "
     "92 minutes about 420 km up and is the brightest thing in the night sky after the Moon and Venus - a steady "
     "white dot gliding faster than any plane, without blinking lights."},
    {48274, "Tiangong_space_station",
     "Tiangong (\"Heavenly Palace\"), China's space station. Its core module Tianhe was launched in 2021; three "
     "astronauts usually live aboard, about 390 km up. Easy to see with the naked eye on a good pass."},
    {20580, "Hubble_Space_Telescope",
     "The Hubble Space Telescope (1990), the size of a bus, about 530 km up. It took many of the most famous "
     "pictures of galaxies and nebulae. On a good pass it is a faint dot moving across the stars."},
    {53807, "AST_SpaceMobile",
     "BlueWalker 3, a test satellite for \"cell towers in space\": 4G/5G straight to ordinary phones. Its 64 m2 "
     "antenna makes it one of the brightest objects in the sky - and a worry for astronomers."},
    {27386, "Envisat",
     "Envisat, ESA's huge Earth-observation satellite (8 tonnes, 26 m long). Contact was lost in 2012; it is now "
     "space debris that will stay up for about 150 years. Still bright when lit by the Sun."},
    {25994, "Terra_(satellite)",
     "Terra (1999), NASA's flagship Earth-observation satellite: clouds, fires, ice, plants. It crosses each "
     "place at about 10:30 in the morning local time (a sun-synchronous orbit)."},
    {27424, "Aqua_(satellite)",
     "Aqua (2002), NASA's satellite for the water cycle: rain, clouds, sea ice and ocean temperature. Terra's "
     "afternoon sister."},
    {49260, "Landsat_9",
     "Landsat 9 photographs all land on Earth every 16 days with 30 m detail. The Landsat picture archive goes "
     "back to 1972 - the longest record of how the planet changes."},
    {57166, "Meteor-M_No.2-3",
     "Meteor-M 2-3, a Russian weather satellite. With a simple antenna and a cheap SDR dongle you can receive "
     "its cloud pictures yourself (LRPT on 137.9 MHz)."},
    {43013, "NOAA-20",
     "NOAA-20 (JPSS-1, 2017), a US polar weather satellite. Its measurements feed weather forecasts all over "
     "the world."},
};

static const sat_info_t STARLINK = {
    0, "Starlink",
    "Starlink, SpaceX's internet-from-space network: thousands of flat satellites about 550 km up. For a few "
    "days after a launch they fly one behind another like a string of pearls (a \"train\") - a surprising sight "
    "- before they rise to their final orbit and become hard to see."};

const sat_info_t *satinfo_find(uint32_t norad, bool starlink)
{
    if (starlink) return &STARLINK;
    for (const sat_info_t &s : SATS)
        if (s.norad == norad) return &s;
    return nullptr;
}

const char *satinfo_generic(void)
{
    return "An artificial satellite. You can see most of them only around dusk and dawn: you are already in the "
           "dark, but the satellite, hundreds of km up, is still lit by the Sun.";
}
