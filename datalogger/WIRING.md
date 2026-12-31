# Zapojení — Arduino Nano datalogger

Společná zem (GND) musí být propojená u všech modulů. Napájení desky: USB, nebo 5V pin, případně VIN 7–12 V.

**Důležité:** tlačítka už jsou zapojená: červené D9 a modré D11. Pin **D11** (modré tlačítko) je na Nanu zároveň MOSI hardwarového SPI, proto SD modul **není** na D11–D13. SD jede přes softwarové SPI na pinech níže. Červené D9 ani modré D11 nepřepojujte.

## Přehled pinů

| Modul | Signál modulu | Pin Nano | Poznámka |
| --- | --- | --- | --- |
| LCD 1602 I2C | GND | GND | |
| LCD 1602 I2C | VCC | 5V | |
| LCD 1602 I2C | SDA | A4 | I2C data |
| LCD 1602 I2C | SCL | A5 | I2C hodiny |
| DHT22 | GND | GND | |
| DHT22 | VCC | 5V | DHT22 umí 3,3–5,5 V |
| DHT22 | DATA | D5 | |
| DHT11 | GND | GND | |
| DHT11 | VCC | 5V | DHT11 umí 3,3–5,5 V |
| DHT11 | DATA | D12 | |
| DS1302 | GND | GND | |
| DS1302 | VCC | 5V | většina modulů 2,0–5,5 V |
| DS1302 | CLK (SCLK) | D2 | |
| DS1302 | DAT (I/O) | D3 | |
| DS1302 | RST (CE) | D4 | |
| SD SPI | GND | GND | |
| SD SPI | VCC | 5V | jen modul s 3,3V regulátorem, viz níže |
| SD SPI | CS | D10 | |
| SD SPI | SCK (CLK) | D6 | |
| SD SPI | MOSI (DI) | D8 | |
| SD SPI | MISO (DO) | D7 | |
| Červené tlačítko | jeden kontakt | D9 | druhý kontakt na GND |
| Modré tlačítko | jeden kontakt | D11 | druhý kontakt na GND |
| Nano | LED | D13 | vestavěná LED, krátce blikne po zápisu |

Nepoužité piny: D0, D1 (sériová linka USB), A0–A3, A6, A7.

## Tlačítka

- červené D9 — další obrazovka, v nastavení času zvyšuje hodnotu
- modré D11 — akce podle obrazovky, v nastavení času další položka

Předpoklad: červené D9 i modré D11 spojují pin se **zemí**. Sketch zapíná vnitřní pull-up (`INPUT_PULLUP`), externí rezistor není potřeba.

Když je červené D9 nebo modré D11 zapojené proti **5 V** (stisk = HIGH), UI nebude fungovat. Pak je potřeba změnit zapojení na GND, nebo v kódu obrátit logiku.

## LCD 1602 s I2C převodníkem

Běžný převodník PCF8574:

- výchozí adresa **0x27**
- druhá častá adresa **0x3F**

Sketch při startu zkusí 0x27 a potom 0x3F. Na LCD se krátce ukáže nalezená adresa. Kontrast se nastavuje trimrem na převodníku.

## DHT22 a DHT11

Data DHT22 jsou na **D5**. Data DHT11 jsou na **D12**.

- Modul se třemi piny (VCC, DATA, GND) má pull-up obvykle už na desce.
- Samotné čidlo DHT22 nebo DHT11 potřebuje mezi DATA a VCC odpor **4,7–10 kΩ**. Bez něj čtení často selže.

## DS1302

Popisky na modulech se liší: CLK = SCLK, DAT = I/O, RST = CE.

Hodiny drží čas jen s osazenou záložní baterií (typicky CR2032). Bez baterie se po odpojení napájení čas ztratí a je nutné ho znovu nastavit.

## SD modul — napájení a úrovně

Karty SD pracují na **3,3 V**. Nano má logiku **5 V**.

1. **Modul s pinem 5V / VCC a vlastním 3,3V regulátorem** (nejčastější destička s AMS1117):  
   VCC → **5V** na Nanu. Tyto moduly mívají i jednoduché přizpůsobení úrovní. Pro tento projekt je to očekávaná varianta.

2. **Modul jen s 3,3 V, bez regulátoru a bez převodníku úrovní:**  
   kartu napájejte **3,3 V**. Pětivoltové signály z Nana (CS, MOSI, SCK) mohou kartu poškodit — je potřeba převodník úrovní, nebo alespoň děliče na CS, MOSI a SCK. Pin **3V3** na Nanu má malý proud (řádově desítky mA). SD karta při zápisu bere víc, proto 3V3 z Nana často nestačí a zápis padá. Stabilnější je modul, který si 3,3 V vyrobí z 5 V.

MISO (DO) jde z karty do Nana. Výstup 3,3 V Nano s 5V logikou obvykle přečte jako HIGH, u některých desek je to na hraně.

Kartu před prvním použitím naformátujte na FAT16 nebo FAT32 (běžné karty do 32 GB).

## Napájení celku

| Zdroj | Kam |
| --- | --- |
| USB Nano, nebo 5V pin | celý logger při práci na stole |
| VIN 7–12 V | když USB není k dispozici |
| GND | společná zem všech modulů |

LCD s podsvícením, SD při zápisu, DHT22 a DHT11 dohromady přes USB zvládnou. Slabý USB zdroj může při zápisu na SD restartovat Nano.
