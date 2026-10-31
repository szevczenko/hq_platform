# Plan migracji hq_platform do architektury docelowej

Status: plan do realizacji. Powiązane: C4 model (`hq_workspace/c4_model`: `workspace.dsl`, ADR 0001–0004, `documentation/04-hq-platform-repo-layout.md`).
Następny dokument po zakończeniu migracji: `hq_led_lamp/docs/MIGRATION_PLAN.md`. Potem: funkcje escape room.

## 1. Założenia (decyzje właściciela)

| # | Decyzja | Konsekwencja |
|---|---|---|
| 1 | `cmd` służy głównie do testów, nieużywany | przerobić: zależności wynikają z defconfig, komendy rejestrują moduły |
| 2 | Architektura i zależności do przerobienia; wszystko steruje defconfig | brak kompatybilności wstecznej; zła kombinacja feature'ów = błąd konfiguracji/kompilacji |
| 3 | Martwy kod do usunięcia | kasujemy `src/app_services`, `src/protocols` i inne niezbudowane (po inwentarzu) |
| 4 | `hq_led_lamp` = docelowy example smart home, dopasowany do nowej wersji | osobny plan po migracji platformy |
| 5 | Projekt przykładowy dla każdej grupy | patrz pkt 5 |
| 6 | Brak produktów i release'u (development) | zero shimów, aliasów, deprecacji; breaking changes dozwolone; nazwy komponentów można zmieniać |

Skutek pkt 6: odpada wcześniejsze założenie "nazwy komponentów IDF bez zmian". Nazwy ujednolicamy do prefiksu `hq_` (np. `wifi` -> `hq_wifi`, `thingsboard` -> `hq_thingsboard`, `cmd` -> `hq_cmd`, `mongoose` -> `hq_mongoose`), ale tylko jeśli koszt jest niski; decyzja w etapie M3.

## 2. Model konfiguracji (defconfig jako źródło prawdy)

Zasady:
1. Każdy komponent ma `Kconfig` z symbolem `HQ_<NAZWA>` (enable) i `depends on`/`select` odzwierciedlającymi realne zależności.
2. Build nie ma listy komponentów "na sztywno": `EXTRA_COMPONENT_DIRS` i `src/CMakeLists.txt` są generowane/filtrowane z konfiguracji (komponent wyłączony = nieobecny w buildzie, nie tylko nieużywany).
3. Niespójna konfiguracja (np. `HQ_THINGSBOARD=y` i `HQ_HOMEASSISTANT=y`) kończy się błędem na etapie Kconfig (`depends on !X`) lub `#error`/`message(FATAL_ERROR)`.
4. Kod komponentu nie zawiera `#include` komponentu, który nie jest zadeklarowany w jego `REQUIRES`; weryfikacja skryptem (pkt 6).
5. Profil = plik `defconfig/<profil>.defconfig`; defconfigi są jedyną definicją produktów. Przykłady i testy wybierają profil.

Drzewo symboli (szkic):

```
HQ_PLATFORM_{POSIX,ESP,ZEPHYR}          # wybór platformy (choice)
HQ_NET            -> HQ_NET_WIFI | HQ_NET_ETH   (choice albo oba; brak = bez sieci)
HQ_WIFI_PROVISIONING depends on HQ_NET_WIFI
HQ_MQTT           depends on HQ_NET
HQ_INTEGRATION  (choice: NONE | THINGSBOARD | HOMEASSISTANT | NODERED)  # jedna naraz
HQ_THINGSBOARD    depends on HQ_MQTT   (HQ_INTEGRATION_THINGSBOARD)
HQ_CAN            depends on HQ_PLATFORM_ESP || ZEPHYR || POSIX(socketcan/vcan)
HQ_CANOPEN        depends on HQ_CAN        (role: MASTER | SLAVE)
HQ_J1939/HQ_ISOBUS depends on HQ_CAN
HQ_UPDATE_CAN     depends on HQ_CANOPEN
HQ_PUZZLE, HQ_SAFETY, HQ_HVAC_CTRL      # domain
HQ_CMD            # CLI; moduły rejestrują komendy gdy są włączone
HQ_APP_GATES_*    # bramki cyklu życia: NETWORK, PROVISIONING, TLS, SYNC, HEARTBEAT
```

## 3. Docelowa struktura repo

```
hq_platform/
├─ Kconfig, CMakeLists.txt, defconfig/
├─ contracts/ (devices, mqtt.asyncapi.yaml, eds)
├─ tools/ (codegen, check_deps.py, check_profiles.sh)
├─ src/
│  ├─ core/         osal, hq_storage, hq_app_services, hq_lifecycle
│  ├─ hal/          hq_hal
│  ├─ io/           hq_input, hq_outputs
│  ├─ domain/       hq_safety, hq_puzzle, hq_hvac_ctrl
│  ├─ connectivity/ hq_net, hq_wifi, hq_wifi_provisioning, hq_mqtt, hq_mongoose, hq_ota_http
│  ├─ fieldbus/     hq_can, hq_canopen, hq_j1939, hq_isobus, hq_update_can
│  ├─ integrations/ hq_thingsboard, hq_homeassistant, hq_nodered_bridge, hq_gateway
│  └─ tools/        hq_cmd
├─ examples/        (pkt 5)
├─ tests/           (lustrzane do src)
└─ docs/
```

Macierz dozwolonych zależności: `documentation/04-hq-platform-repo-layout.md` w c4_model (pkt 4). Egzekwowana przez `tools/check_deps.py`.

## 4. Etapy migracji

Każdy etap to osobny, budujący się PR/commit; kryterium wejścia do następnego = wszystkie kryteria wyjścia spełnione.

### M0 – Porządki i siatka bezpieczeństwa
- Inwentarz niezbudowanego kodu; usunięcie `src/app_services`, `src/protocols`, pustego `hq_platform/c4_model`, zdublowanego `docs/HQ_PLATFORM_C4_ARCHITECTURE.md` (źródło: c4_model).
- Usunięcie komentarzy `TASK-xxx`, clang-format + hook (z ToDo).
- Zapisanie bazowych wyników: pełne `posix` build + testy, build `esp`.
- Dodać `tools/check_deps.py`: parsuje `REQUIRES/PRIV_REQUIRES` i `#include`, wykrywa cykle i naruszenia macierzy (na starcie tryb raportu).
- Wyjście: baseline zielony, brak martwego kodu.

### M1 – Infrastruktura defconfig
- Kconfig per komponent (obecnie tylko osal, cmd, mongoose, wifi_provisioning) + wszystkie symbole z pkt 2.
- Wspólny mechanizm: `cmake/hq_components.cmake` – komponent rejestrowany tylko gdy symbol włączony; jedna lista źródeł dla ESP i POSIX (usunięcie podwójnej ręcznej listy).
- Walidacja kombinacji w CMake (`FATAL_ERROR`).
- Skrypt `tools/check_profiles.sh`: buduje każdy defconfig z `defconfig/` (POSIX + ESP) w CI.
- Wyjście: istniejące profile (`esp`, `posix`, `posix_minimal`, provisioning) budują się bez zmiany zachowania.

### M2 – Odsprzęgnięcie zależności (zgodnie z ADR 0004, pkt 5)
1. `osal`: usunąć zależność od Mongoose; OTA po HTTP -> `hq_ota_http` (connectivity); w osal zostaje API slotów/rollbacku/confirm.
2. `mqtt_app`, `mqtt_config` -> `hq_mqtt` (wymienialny backend: Mongoose lub esp-mqtt).
3. `hq_net`: backend Wi-Fi/Eth/brak z Kconfig; `wifi` opcjonalne.
4. `hq_app_state`: bramki z Kconfig (`HQ_APP_GATES_*`); owner `THINGSBOARD` -> `INTEGRATION`; profil bez sieci przechodzi FS -> CONFIG -> ONLINE (lub HEARTBEAT).
5. `hq_device_info`: `thingsboard_name` -> `integration_id`, podbicie `schema_version` (bez migracji danych – brak produktów).
6. `hq_cmd`: rejestracja komend przez moduły (sekcja linkera / `hq_cmd_register`); brak `REQUIRES` na wifi/mongoose/TB; zestaw komend wynika z defconfig.
7. `thingsboard` zależy tylko od `hq_mqtt` + `hq_app_services` (nie od całego Mongoose).
- Wyjście: nowy profil `posix_core_only` (tylko core+hal+cmd) i `esp_core_only` budują się; `check_deps.py` w trybie blokującym bez naruszeń.

### M3 – Przeniesienie katalogów i nazwy
- `git mv` do struktury z pkt 3; ujednolicenie nazw komponentów (`hq_` prefiks) tam, gdzie to ma sens.
- Aktualizacja: root `CMakeLists.txt`, `cmake/hq_components.cmake`, README, docs, tests, examples, Kconfig `source`.
- Brak symlinków i aliasów (brak konsumentów poza `hq_led_lamp`, migrowanym osobno).
- Wyjście: wszystkie profile i testy zielone po przenosinach; zero zmian logiki w tym etapie.

### M4 – Nowe warstwy (szkielety, bez pełnej funkcjonalności)
- `hq_can` (ESP TWAI + POSIX SocketCAN/vcan), `hq_canopen` (spike: CANopenNode na ESP32 TWAI), `hq_safety` (timeout/heartbeat/fail-safe, czysta logika bez I/O), `hq_puzzle` (vtable, stany – wg `02-escape-room.md`), `hq_update_can` (interfejs).
- `contracts/` + pierwszy codegen: nagłówki encji i topiki MQTT.
- Wyjście: testy jednostkowe POSIX (vcan) dla `hq_safety` i `hq_puzzle`; spike CANopen opisany w ADR (wybór biblioteki).

### M5 – Projekty przykładowe (pkt 5) i profile
Wszystkie w `examples/<grupa>/`, każdy z własnym defconfig w `defconfig/` i krótkim README, budowany w CI.

### M6 – Domknięcie
- Aktualizacja README, `docs/*` (build system, Kconfig guide), diagram w c4_model zgodny z kodem.
- Tag `v0.1.0` (pierwszy release po migracji) – opcjonalnie.
- Rozpoczęcie `hq_led_lamp/docs/MIGRATION_PLAN.md`.

## 5. Projekty testowe (example per grupa)

| Grupa | Przykład | Profil | Co pokazuje | Cel buildu |
|---|---|---|---|---|
| Core/narzędzia | `examples/core_cli` | `core_only` | osal, storage, hq_cmd bez sieci | POSIX + ESP |
| Smart home (Wi-Fi) | `hq_led_lamp` (osobne repo, docelowy) + minimalny `examples/smart_home_button` | `smart_home_wifi` | Wi-Fi, provisioning, MQTT, TB lub HA | ESP |
| Integracja HA | `examples/smart_home_ha` | `smart_home_ha` | HA MQTT discovery, wybór integracji w defconfig | POSIX + ESP |
| HVAC | `examples/hvac_central` + `examples/hvac_node` | `hvac_central`, `hvac_node` | router CANopen, bezpieczne zatrzymanie, tryb ręczny | POSIX(vcan) + ESP |
| Escape room | `examples/puzzle_node` + `examples/escape_gateway` | `puzzle_node`, `escape_gateway` | Puzzle API, timeout/odblokowanie, CAN->MQTT | POSIX(vcan) + ESP |
| Rolnictwo | `examples/agri_ecu_cover_crop` | `agri_ecu` | J1939/ISOBUS stub, heartbeat, update interface | POSIX(vcan) + ESP |
| Fieldbus/FOTA | `examples/can_fota` | `puzzle_node` + `HQ_UPDATE_CAN` | SDO block / FOTA po CAN | POSIX(vcan) |

Zasada: przykłady Wi-Fi tylko ESP/POSIX z brokerem w CI; przykłady CAN najpierw na wirtualnym CAN (vcan), HIL później. Istniejące `examples/common/thingboard_*` przenieść pod `examples/integrations/thingsboard/`.

## 6. Bramki jakości (CI)

1. Build każdego defconfig z `defconfig/` (POSIX; ESP gdzie ESP-IDF dostępne).
2. Test negatywny: zabronione kombinacje (TB+HA, MQTT bez NET) muszą failować na konfiguracji.
3. `check_deps.py`: zero cykli, zero naruszeń macierzy, zero `#include` poza `REQUIRES`.
4. Testy jednostkowe (Unity) istniejące + nowe; ASAN/TSAN jak dotychczas.
5. Rozmiar: raport rozmiaru obrazu dla `core_only` vs `smart_home_wifi` (brak regresji bez uzasadnienia).

## 7. Ryzyka

| Ryzyko | Środek zaradczy |
|---|---|
| Duży zakres M2 psuje testy Wi-Fi/TB | małe commity, baseline z M0, testy po każdym punkcie |
| Generowanie listy komponentów w ESP-IDF (komponenty wykrywane przed Kconfig) | w ESP: `EXTRA_COMPONENT_DIRS` zawsze pełne, a wyłączony komponent rejestruje się jako pusty (`idf_component_register()` bez źródeł) – do potwierdzenia w spike M1 |
| Porty CANopenNode/AgIsoStack++ na ESP32 | spike w M4, decyzja w ADR |
| Rollback OTA wyłączony w sdkconfig przykładu | włączyć w defconfig ESP (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`) w M1/M5 |
| Dryf dokumentacji względem kodu | M6 + DSL jako źródło dla profili |

## 8. Kolejność po migracji

1. `hq_led_lamp/docs/MIGRATION_PLAN.md` (dopasowanie do nowych ścieżek, defconfig, profilu `smart_home_wifi`).
2. Escape room: `hq_puzzle` -> węzeł RFID -> gateway MQTT -> Node-RED -> `screen-ctrl` (poza repo) -> FOTA po CAN.
