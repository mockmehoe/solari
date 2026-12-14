# solari

wyszukiwarka kolei i ich opóźnień w czasie rzeczywistym, działająca w terminalu i napisana w C. korzysta z oficjalnego [otwartego api plk](https://pdp-api.plk-sa.pl/api-documentation), aby wyświetlać rozkład, rzeczywiste czasy i opóźnienia na stacjach.

## wymagania

- kompilator C11
- GNU Make
- libcurl
- POSIX threads

na macOS zainstaluj xcode command line tools. na linuxie zainstaluj `clang`,
`build-essential` i `libcurl4-openssl-dev`.

## platformy

solari jest obecnie obsługiwane na macOS i Linuksie. wsparcie dla Windows
zostanie dodane później. aplikacja powinna działać również w Termuxie i iSH,
ale `your experience may vary`.

## kompilacja i uruchomienie

do działania aplikacji potrzebny jest aktywny klucz api plk. możesz go uzyskać po wypełnieniu formularza na [tej stronie](https://pdp-api.plk-sa.pl/). następnie skompiluj i uruchom aplikację:

```sh
make
./solari
```

przy pierwszym uruchomieniu, jeśli `SOLARI_API_KEY` nie jest ustawiony,
aplikacja poprosi o wklejenie klucza. zapisze go w
`~/.config/solari/api-key` z uprawnieniami tylko dla bieżącego użytkownika
i doda do konfiguracji powłoki wpis wczytujący klucz przy kolejnych sesjach.
możesz też ustawić `SOLARI_API_KEY` samodzielnie przed uruchomieniem:

```sh
export SOLARI_API_KEY='twój-klucz-api'
```

## licencja

solari jest udostępniane na licencji [mit](./LICENSE).

