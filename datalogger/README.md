# Arduino Nano — záznamník teploty a vlhkosti

Měří DHT22 **jednou za hodinu**, ukládá CSV na SD kartu a na LCD 1602 ukazuje poslední měření, stav a čas. Počítá se s až **6 měsíci** provozu (asi 4400 záznamů). Data DHT22 jsou na **D5**. Pin **D12** zůstává volný. Dvě tlačítka: červené D9 a modré D11.

Zapojení je v [WIRING.md](WIRING.md). Sketch: [datalogger.ino](datalogger.ino).

## Knihovny

DHT22 čte knihovna **DHT sensor library** od Adafruit (`#include <DHT.h>`). K ní je nutná i **Adafruit Unified Sensor**.

Nainstalujte přesně tyto dvě knihovny:
- **DHT sensor library** od Adafruit
- **Adafruit Unified Sensor**

V Arduino IDE: Správce knihoven, nainstalovat:

| Knihovna | Autor / název ve správci |
| --- | --- |
| DHT sensor library | Adafruit |
| Adafruit Unified Sensor | Adafruit |
| LiquidCrystal I2C | Frank de Brabander |
| Rtc by Makuna | Makuna |
| SdFat | Bill Greiman |

Deska: **Arduino Nano**, procesor ATmega328P. U starších klonů zvolte bootloader **ATmega328P (Old Bootloader)**.

Modré tlačítko je na **D11**, což je zároveň MOSI hardwarového SPI. SD proto používá softwarové SPI. Knihovna SdFat to musí vědět ve všech svých souborech, ne jen ve sketchi.

Po instalaci SdFat jednou spusťte:

```bash
bash datalogger/enable_softspi.sh
```

Skript v nainstalované knihovně SdFat nastaví `SPI_DRIVER_SELECT` na `2`. Stejnou změnu lze udělat ručně v `SdFat/src/SdFatConfig.h`. Bez tohoto kroku se sketch může přeložit, ale SD karta by mluvila na špatných pinech.

Příkazová řádka (`arduino-cli`):

```bash
arduino-cli core install arduino:avr
arduino-cli lib install "DHT sensor library" "Adafruit Unified Sensor" "LiquidCrystal I2C" "Rtc by Makuna" "SdFat"
bash datalogger/enable_softspi.sh
arduino-cli compile --fqbn arduino:avr:nano datalogger
```

Nebo bez úpravy knihovny, příznak musí platit pro celý překlad:

```bash
arduino-cli compile --fqbn arduino:avr:nano \
  --build-property compiler.cpp.extra_flags=-DSPI_DRIVER_SELECT=2 \
  --build-property compiler.c.extra_flags=-DSPI_DRIVER_SELECT=2 \
  datalogger
```

Když nahrávání selže kvůli synchronizaci, zkuste:

```bash
arduino-cli compile --fqbn arduino:avr:nano:cpu=atmega328old datalogger
```

## První spuštění

1. Zapojte moduly podle WIRING.md. Data DHT22 patří na D5, pin D12 nechte volný. Vložte SD kartu FAT16/FAT32. Pokud už existuje `HUMILOG.CSV` s hlavičkou `datetime,temperature_c,humidity_pct`, logger do něj jen připisuje. Přejmenování není potřeba. Pokud na kartě zůstal pětisloupcový soubor z verze se dvěma čidly, přejmenujte ho. Do takového souboru se třísloupcové řádky nepřipisují.
2. Nahrajte sketch.
3. Na LCD se ukáže `DATALOGGER` a adresa LCD (`0x27` nebo `0x3F`).
4. Výchozí obrazovka ukazuje poslední měření a aktuální datum s časem. Když čas není nastavený, na druhém řádku je `nastav cas`. Bez platného času se na SD nic nezapisuje.

Sériový monitor: 9600 baudů. Každé měření a zápis se vypíše.

## Tlačítka

Předpoklad zapojení: stisk spojí pin se zemí.

Výchozí obrazovka:

1. řádek — teplota, `°C`, šipka, vlhkost, `%` a šipka, například `23.5°C↑ 45.2%↓`. Šipka nahoru znamená nárůst proti předchozímu úspěšnému měření, šipka dolů pokles. Bez předchozího měření nebo při stejné hodnotě je místo šipky mezera. Řádek má nejvýš 16 znaků.
2. řádek — aktuální datum a čas, například `31.12. 16:48:00`

| Tlačítko | Krátký stisk | Dlouhý stisk (~1 s) |
| --- | --- | --- |
| **červené D9** | mimo nastavení času změří DHT22, obnoví LCD včetně šipek a při nastaveném čase připíše řádek do CSV; při nastavení času zvýší položku | uloží nastavovaný čas |
| **modré D11** | na chvíli ukáže stav, pak se vrátí výchozí obrazovka | otevře nastavení času |

Stav ukazuje SD OK/NE, RTC OK/NE, počet záznamů nebo chybu. Po asi 3 sekundách se LCD vrátí na výchozí obrazovku.

### Nastavení času

1. Dlouze stiskněte modré D11.
2. Krátké červené D9 zvyšuje právě upravovanou položku.
3. Krátké modré D11 přejde na další položku: rok → měsíc → den → hodina → minuta → znovu rok.
4. Dlouhé červené D9 čas uloží do DS1302. Sekundy se nastaví na 0.
5. Dlouhé červené D9 nastavení neruší. Uloží čas.

Čas držte v DS1302, ideálně se záložní baterií.

Čas držte v DS1302, ideálně se záložní baterií.

## Záznam na SD

Soubor v kořeni karty: **`HUMILOG.CSV`**

```text
datetime,temperature_c,humidity_pct
2026-12-31 14:00:00,22.0,40.5
```

- `datetime` — místní čas z DS1302, `RRRR-MM-DD HH:MM:SS`
- `temperature_c` — teplota z DHT22 ve stupních Celsia, jedno desetinné místo
- `humidity_pct` — vlhkost z DHT22 v procentech, jedno desetinné místo

Existující soubor se stejnou třísloupcovou hlavičkou se nemaže ani nepřejmenovává. Nové řádky se připíšou na konec. Pětisloupcový soubor z verze se dvěma čidly logger nepřepisuje: přejmenujte ho, aby vznikl nový `HUMILOG.CSV`.

Automatický zápis proběhne jednou v každé kalendářní hodině, jakmile logger hodinu uvidí a čas je platný. Po výpadku se doplní jeden záznam za aktuální hodinu; hodiny, kdy byl logger vypnutý, se zpětně nedopočítají.

Zápis probíhá automaticky jednou za hodinu. Ruční měření spouští krátký stisk červeného D9 mimo nastavení času. Když čas není nastavený, měření se na LCD ukáže včetně šipek, ale na SD se nezapíše.

Soubor se jen připojuje. 6 měsíců hodinových záznamů je zhruba 150–200 kB. Starší řádky sketch nemaže. Kartu vytahujte až po odpojení napájení, nebo aspoň mimo okamžik zápisu (vestavěná LED D13 při zápisu krátce blikne).

## Co sketch hlídá

- bez SD karty dál měří a ukazuje hodnoty, zápis se opakuje každých 30 s
- chyba DHT22 při startu nebo hodinovém měření: řádek se nezapíše a další automatický pokus je až asi za 30 s. Na LCD zůstane poslední úspěšné měření. Na sériové lince se vypíše nejvýš jedna chyba, potom úspěšné měření. Čtení čidla má odstup 2,5 s.
- neplatný čas: zápis počká, dokud čas nenastavíte
- poslední zapsaná hodina je v EEPROM, aby restart ve stejné hodině nezdvojil automatický záznam
