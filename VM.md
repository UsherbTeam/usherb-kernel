# Как запустить Usherb Kernel с GNU Bash

Для первого запуска используйте QEMU. Установка гостевой ОС и подготовка
разделов не требуются. Ядро загружается с ISO при каждом старте, а все
изменения файлов остаются на отдельном виртуальном диске.

Для работы с программами из пакетов после запуска откройте [гайд по APT и Pacman](PACKAGES.md).

## 1. Получите готовую сборку

1. Войдите в GitHub с доступом к приватному репозиторию
   [UsherbTeam/usherb-kernel](https://github.com/UsherbTeam/usherb-kernel).
2. Откройте [Actions](https://github.com/UsherbTeam/usherb-kernel/actions).
   Выберите успешный запуск **Boot GNU Bash on Usherb** на ветке
   `codex/usherb-console`. Нужна сборка с зелёной отметкой.
3. Внизу страницы в **Artifacts** скачайте **usherb-bash-x86_64**.
   Второй архив **usherb-sources** содержит исходники этой сборки.
   Срок хранения архивов в Actions составляет 14 дней.
4. Распакуйте ZIP в новую пустую папку. Внутри вы найдёте
   `run.sh`, `host/packages.py`, `build/usherb.iso`, `build/empty.img`, руководство и файлы лицензий.
   Перед обновлением сохраните копию своего диска `data.img`.
5. Откройте терминал в распакованной папке, где лежит `run.sh`.

## 2. Установите QEMU на основной системе

В Arch Linux установите пакет с графическим окном QEMU.

```sh
sudo pacman -S --needed qemu-desktop
```

В Debian или Ubuntu установите следующие пакеты.

```sh
sudo apt update
sudo apt install qemu-system-x86 qemu-system-gui seabios
```

В Windows установите [QEMU для Windows](https://www.qemu.org/download/#windows).
Откройте PowerShell в распакованной папке. Если команда отсутствует в PATH,
используйте полный путь из следующего раздела.

## 3. Запустите виртуальную машину

В Linux достаточно одной команды в папке с распакованной сборкой.

```sh
sh run.sh
```

Скрипт находит ISO рядом с собой и открывает консоль в текущем терминале.
При первом старте он создаёт `data.img` из шаблона `build/empty.img`.
При следующих запусках используется существующий диск. Его можно перенести
в папку с новой сборкой при выключенной виртуальной машине. Права
администратора, разрешение на исполнение скрипта и компилятор не нужны.

Если удобнее отдельное окно QEMU с текстовым экраном, выполните
`sh run.sh --window`. Запускайте только один экземпляр с данным диском.
Для режима с окном в Debian или Ubuntu нужен пакет `qemu-system-gui`.

В Windows при стандартном пути установки выполните в PowerShell следующие команды. Первая создаёт диск только при его отсутствии.

```powershell
if (-not (Test-Path .\data.img)) { Copy-Item .\build\empty.img .\data.img }
& "C:\Program Files\qemu\qemu-system-x86_64.exe" -machine pc -accel tcg -m 256M -boot order=d -cdrom build/usherb.iso -drive "file=data.img,format=raw,if=ide,index=0" -nic none -monitor none
```

QEMU эмулирует процессор программно, поэтому KVM и права администратора
для запуска не нужны. И в окне QEMU, и в терминале используется только текстовая консоль.

| Настройка | Значение |
| --- | --- |
| Архитектура | x86-64, одна виртуальная CPU |
| Машина | PC с чипсетом i440FX и BIOS SeaBIOS |
| ОЗУ | 256 МиБ |
| CD/DVD | `build/usherb.iso`, загрузка первым |
| Диск | `data.img`, RAW, 4 МиБ, IDE Primary Master |
| Экран и клавиатура | VGA, PS/2, английская раскладка US |
| Сеть | Отключена |

## 4. Проверьте Bash и диск

При запуске в отдельном окне щёлкните внутри него. Дождитесь `root@usherb:/#`. Введите
команды по одной. Каждый раз дожидайтесь следующего приглашения.

```bash
echo "$BASH_VERSION"
echo "$((6 * 7))"
ls /
cat /etc/os-release
mkdir /home/demo
cd /home/demo
echo 'for n in 1 2 3; do echo "step $n"; done' > demo.sh
bash demo.sh
```

Первая команда должна показать версию GNU Bash, вторая — число 42.
Сценарий выводит три строки от `step 1` до `step 3`. Для проверки постоянного
хранения введите `reboot`. После загрузки выполните следующее.

```bash
cat /home/demo/demo.sh
source /home/demo/demo.sh
```

Сценарий должен сохраниться. Команда `exit` завершает Bash и открывает
консоль восстановления. Вернуться к Bash можно перезагрузкой через `reboot`.
Для остановки введите `halt`, затем закройте окно QEMU. Если работаете
через последовательный порт, завершите QEMU из терминала хоста с помощью
Ctrl+C. Сохраните `data.img` до следующего запуска.

## 5. Соберите из исходников, если архив недоступен

Самый простой вариант сборки — Ubuntu 24.04 на x86-64 с включённым репозиторием
Universe. Для клонирования приватного проекта нужен доступ GitHub через Git.
Выполните команды на хосте в новой рабочей папке.

```sh
sudo apt update
sudo apt install git build-essential bash-static apt dpkg grub-common grub-pc-bin mtools xorriso e2fsprogs qemu-system-x86 qemu-system-gui seabios python3
git clone --branch codex/usherb-console https://github.com/UsherbTeam/usherb-kernel.git usherb-vm
cd usherb-vm
make -j2
make test
make run
```

При первой сборке необходим интернет. APT скачает пакеты hello, busybox-static
и libc6 без установки их на хост. Для запуска в терминале используйте `make run-serial`. Для другого пути к
статическому бинарнику задайте `make BASH_STATIC=/путь/к/bash-static`. Обычный
динамически связанный `/bin/bash` не подходит. В Arch удобнее использовать
готовый архив либо собирать в Ubuntu. Команда `make clean` сохраняет диск.
Создать отдельный пустой образ с другим именем можно через
`make run DISK=experiment.img`.

## 6. Если что-то пошло не так

| Симптом | Что проверить |
| --- | --- |
| Машина не загружается | Выберите BIOS, загрузку с CD и файл ISO. Режим UEFI не поддерживается. |
| Появилась надпись `Usherb recovery console` | Проверьте 256 МиБ памяти и сборку с GNU Bash. Перезагрузитесь с подключённым ISO. |
| Видно `Filesystem unavailable` | Убедитесь, что `data.img` подключён первым диском IDE и лежит в текущей папке. SATA и VirtIO не поддерживаются. |
| Нет окна QEMU | Команда `sh run.sh` открывает консоль в терминале. Для окна выполните `sh run.sh --window`. |
| Устройство занято | Завершите другую копию QEMU. Не открывайте диск на запись одновременно на хосте и в виртуалке. |
| Команда не найдена | Доступны встроенные команды Bash и небольшой набор утилит Usherb, перечисленный в README. |

После полного завершения виртуальной машины можно безопасно проверить
копию диска из Linux без монтирования и исправлений.

```sh
e2fsck -fn data.img
debugfs -R 'cat /home/demo/demo.sh' data.img
```
