# Запуск Usherb Kernel 0.6

Для готовой сборки нужны Linux или WSL2, QEMU для x86-64 и Python 3.
Установка ОС внутри виртуальной машины не требуется.

## 1. Получите образ

1. Войдите в GitHub с доступом к приватному репозиторию.
2. Откройте [Boot GNU Bash on Usherb для ветки codex/usherb-console](https://github.com/UsherbTeam/usherb-kernel/actions/workflows/boot.yml?query=branch%3Acodex%2Fusherb-console).
   Выберите успешный запуск для версии 0.6.
3. В разделе **Artifacts** скачайте **usherb-bash-x86_64**. Архив **usherb-sources**
   содержит соответствующие исходники. Срок хранения в Actions — 14 дней.
4. Распакуйте весь ZIP в новую папку. Сохраните структуру каталогов `build/` и `host/`.

### Обновление с версий 0.4 и 0.5

Закройте QEMU, сохраните старую папку и распакуйте новый архив отдельно.
Чтобы перенести свои файлы и программы, скопируйте `data.img` и `packages.img`
в новую папку до первого запуска. Старая папка `build/` не нужна. Диск пакетов
из версии 0.4 сохранит размер 24 МиБ. Если нужен новый диск на 64 МиБ,
оставьте старый `packages.img` в прежней папке и установите программы заново.

Команда `fbtest` входит в образ. Пример `/root/pixels.py` появляется только
на новом `data.img`. Его исходник есть в ZIP в каталоге `examples/`.

## 2. Подготовьте основную систему

В Windows используйте WSL2. Если Ubuntu ещё нет, в PowerShell от имени
администратора выполните `wsl --install -d Ubuntu`. При необходимости
перезагрузите Windows. Откройте Ubuntu и выполняйте дальнейшие команды там.
Архив удобнее распаковать в домашний каталог Linux.

На Ubuntu или Debian установите зависимости запуска.

```sh
sudo apt update
sudo apt install qemu-system-x86 seabios python3
```

На Arch Linux выполните следующую команду.

```sh
sudo pacman -S --needed qemu-desktop python curl zstd
```

Для отдельного окна в Ubuntu и Debian дополнительно нужен `qemu-system-gui`.
Для [импорта новых программ](PACKAGES.md) нужен подходящий менеджер пакетов на хосте.

## 3. Откройте консоль

В каталоге с `run.sh` запустите машину от обычного пользователя.

```sh
sh run.sh
```

| Команда на хосте | Режим |
| --- | --- |
| `sh run.sh` | Терминал, программная эмуляция QEMU TCG, сеть через NAT |
| `sh run.sh --window` | Окно QEMU, текст 80×25, графика 800×600, клавиатура PS/2 (US) |
| `sh run.sh --kvm` | Ускорение CPU на Linux x86-64 при доступе к `/dev/kvm` |
| `sh run.sh --offline` | Без сетевой карты и помощника загрузки пакетов |

Виртуальная машина использует PC i440FX, SeaBIOS, один процессор и 320 МиБ ОЗУ.
Ядро отображает первые 288 МиБ памяти. Оно загружается с ISO при каждом старте.
UEFI, SATA и VirtIO для этой конфигурации не поддерживаются.

Для [графики](GRAPHICS.md) выберите `sh run.sh --window`. В Windows
для окна потребуется WSLg или доступный графический сервер. Проверьте
версию командой `uname -r` в Usherb. В версии 0.6 выполните `fbtest`.
Нажмите Enter в окне виртуальной машины для возврата к Bash.

## 4. Проверьте Bash, диск и сеть

Дождитесь приглашения `root@usherb:/#`. Вводите команды по одной.

```bash
echo "$BASH_VERSION"
ls /
cat /etc/os-release
echo 'echo "Hello from $BASH_VERSION"' > /tmp/hello.sh
bash /tmp/hello.sh
```

В обычном режиме можно проверить сетевую карту, DNS и HTTP.

```bash
net status
net dns example.com
net get example.com /
```

QEMU предоставляет гостю RTL8139 и NAT через основную систему. Адрес гостя
`10.0.2.15`, шлюз `10.0.2.2`, DNS `10.0.2.3`. Реализованы ARP, IPv4 и часть
UDP и TCP. `net get` отправляет HTTP/1.0 на порт 80 без шифрования.
Не передавайте пароли. Доступ к внешним сайтам зависит от сети хоста.
NAT не изолирует гостя от сети.

## 5. Завершение работы и сохранение данных

- `reboot` перезапускает Usherb. Для проверки файла после перезапуска
  выполните `cat /tmp/hello.sh`.
- `exit` завершает Bash и открывает консоль восстановления. В ней доступна
  команда `reboot` для возврата к Bash.
- Для остановки введите `halt`, затем закройте окно QEMU или нажмите Ctrl+C
  в терминале хоста.

При первом запуске создаются два постоянных диска. `data.img` хранит файлы
на ext2 (4 МиБ), `packages.img` хранит импортированные программы (64 МиБ данных в новой версии).
После закрытия QEMU сохраните оба файла перед обновлением сборки.
Не открывайте один диск на запись одновременно в двух процессах.

При ошибке `Filesystem unavailable` проверьте наличие `data.img` и подключение
первым диском IDE. Из Linux после выхода из QEMU можно проверить диск без записи.

```sh
e2fsck -fn data.img
debugfs -R 'cat /tmp/hello.sh' data.img
```

## Сборка из исходников

Подойдёт Ubuntu 24.04 x86-64 с репозиторием Universe, доступом к GitHub
и интернетом для скачивания пакетов. Выполните на хосте в новой рабочей папке.

```sh
sudo apt update
sudo apt install git build-essential bash-static apt dpkg grub-common grub-pc-bin mtools xorriso e2fsprogs qemu-system-x86 seabios python3
git clone --branch codex/usherb-console https://github.com/UsherbTeam/usherb-kernel.git usherb-vm
cd usherb-vm
make -j2
make test
sh run.sh
```

Для сборки нужен статический GNU Bash. Чтобы указать другой путь к нему,
используйте `make BASH_STATIC=/путь/к/bash-static`. Обычный динамический
`/bin/bash` для загрузочного модуля не подходит.
