# Mesa Demos 9.0.0

Файл [es2tri.c](es2tri.c) взят без изменений из проекта Mesa Demos.
Авторские права VMware, Inc., 2008. Условия MIT приведены в начале
самого файла и сохраняются вместе с ним в Native.

* [Релиз mesa-demos-9.0.0](https://gitlab.freedesktop.org/mesa/demos/-/tree/mesa-demos-9.0.0)
* [Исходник в зеркале проекта](https://github.com/mirror/mesa-demos/blob/661681767bfb4e8f136aac1fd7934e6b0fa46d29/src/egl/opengles2/es2tri.c)
* Commit `661681767bfb4e8f136aac1fd7934e6b0fa46d29`
* Git blob SHA-1 `f030a367622f2cfa316bbcec26b506364adc159a`

Сборка проверяет идентификатор файла. В отдельной программе
`svga-es2tri` остаётся исходная точка входа. Для автоматической проверки
`svga-es2check` использует те же функции создания окна, матриц,
шейдеров и отрисовки, задаёт два положения и проверяет результат.
