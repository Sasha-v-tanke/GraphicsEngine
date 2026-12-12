# Math — векторы, преобразования и камера

Типы `NMath` описывают позиции, направления, повороты и матрицы для передачи в API движка. Подключайте публичные заголовки из `<GraphicsEngine/math/...>`. Для установленного пакета используйте цель [`GraphicsEngine::GraphicsEngine`](../../cmake/README.md#устанавливаемый-пакет).

## Быстрый старт

Перенесём локальную точку на три единицы вправо, построим камеру на оси `+Z` и получим координаты отсечения.

```cpp
#include <cassert>
#include <numbers>

#include <GraphicsEngine/math/camera.h>
#include <GraphicsEngine/math/matrix.h>
#include <GraphicsEngine/math/transform.h>
#include <GraphicsEngine/math/vector.h>

int main() {
    const NMath::Transform transform{.Translation = {3.0F, 0.0F, 0.0F}};
    const NMath::Mat4 model = NMath::ComposeTransform(transform);
    const NMath::Mat4 view = NMath::LookAt({0.0F, 0.0F, 5.0F}, {}, {0.0F, 1.0F, 0.0F});
    const NMath::Mat4 projection = NMath::Perspective({
            .VerticalFovRadians = std::numbers::pi_v<float> / 3.0F,
            .AspectRatio = 16.0F / 9.0F,
            .NearPlane = 0.1F,
            .FarPlane = 100.0F,
    });
    const NMath::Vec4 localOrigin{0.0F, 0.0F, 0.0F, 1.0F};
    const NMath::Vec4 clip = (projection * view * model) * localOrigin;
    assert(clip.W > 0.0F);
    const float depth = clip.Z / clip.W;
    assert(depth >= 0.0F && depth <= 1.0F);
}
```

## Координаты и единицы

- Мир правосторонний: `+X` вправо, `+Y` вверх, вперёд вдоль `-Z`. Поэтому `Cross(+X, +Y)` направлен вдоль `+Z`.
- Координаты и расстояния задавайте в согласованных единицах сцены. Масштаб и `AspectRatio` безразмерны. Углы задаются в радианах.
- Матрицы хранятся по столбцам и умножаются на вектор-столбец справа. В `left * right * point` сначала действует `right`.
- Для affine-преобразования задавайте `W = 1` у точки и `W = 0` у направления. Для проекции после отсечения поделите `X`, `Y`, `Z` на ненулевой `W`. В NDC ближняя плоскость имеет глубину 0, дальняя — 1.

## Векторы и матрицы

| Вызов | Параметры и результат | Ограничения |
| --- | --- | --- |
| `Vec2`, `Vec3`, `Vec4` | Значения с компонентами `float` от `X` до `Y`, `Z` или `W`. По умолчанию компоненты нулевые. | `Vec4{}` задаёт нулевой вектор. Для однородной точки явно укажите `W = 1`. |
| `left + right`, `left - right`, `vector * scale` | Покомпонентная сумма, разность и умножение на `float`. | Векторы одного типа. Скаляр передаётся справа. |
| `Dot(left, right)`, `Cross(left, right)` | Для двух `Vec3` возвращают скалярное произведение и правостороннее векторное произведение. | Параллельные векторы дают нулевое векторное произведение. |
| `Length(vector)`, `Normalize(vector)` | Возвращают евклидову длину `Vec3` и вектор единичной длины того же направления. | Для нормализации нужна конечная ненулевая длина. |
| `Mat4{}`, `Mat4(values)`, `Mat4::Identity()` | Создают нулевую, заданную или единичную матрицу. `Mat4::Values` содержит 16 `float` по столбцам. | Порядок массива — `column * 4 + row`. |
| `matrix(row, column)`, `GetValues()` | Читают элемент или возвращают ссылку на него у изменяемой матрицы. `GetValues` даёт константную ссылку на массив. | Индексы от 0 до 3, проверка границ отсутствует. Ссылка привязана к сроку жизни матрицы. |
| `left * right`, `matrix * vector` | Возвращают композицию `Mat4` или преобразованный `Vec4`. | Чтобы применить преобразования в заданном порядке, записывайте первое справа. |

```cpp
#include <cassert>

#include <GraphicsEngine/math/matrix.h>
#include <GraphicsEngine/math/vector.h>

void MakeBasisAndTranslation() {
    const NMath::Vec3 right{1.0F, 0.0F, 0.0F};
    const NMath::Vec3 up{0.0F, 1.0F, 0.0F};
    const NMath::Vec3 diagonal = (right + up) * 2.0F - up;
    const NMath::Vec3 normal = NMath::Normalize(NMath::Cross(right, diagonal));
    assert(NMath::Dot(normal, right) == 0.0F && NMath::Length(normal) == 1.0F);

    NMath::Mat4 translation = NMath::Mat4::Identity();
    translation(0, 3) = 4.0F;
    const NMath::Mat4 copy{translation.GetValues()};
    const NMath::Vec4 point = copy * NMath::Vec4{1.0F, 0.0F, 0.0F, 1.0F};
    const NMath::Vec4 direction = copy * NMath::Vec4{1.0F, 0.0F, 0.0F, 0.0F};
    assert(copy(0, 3) == 4.0F && point.X == 5.0F && direction.X == 1.0F);
}
```

## Поворот и локальное преобразование

| Вызов | Параметры и результат | Ограничения |
| --- | --- | --- |
| `Quat{}`, `Normalize(quaternion)` | `Quat` хранит `X, Y, Z, W`. По умолчанию это единичный поворот `{0, 0, 0, 1}`. `Normalize` возвращает единичный кватернион. | Для нормализации нужна конечная ненулевая норма. |
| `AngleAxis(radians, axis)` | Строит правосторонний поворот на угол вокруг оси `Vec3` и нормализует ось. | Нужны конечный угол и ось конечной ненулевой длины. |
| `left * right`, `ToMatrix(quaternion)` | Композиция сначала применяет правый поворот. `ToMatrix` возвращает матрицу вращения `Mat4`. | Для вращений передавайте единичные кватернионы. При накоплении поворотов нормализуйте результат по мере необходимости. |
| `ComposeTransform(transform)` | Берёт `Translation`, `Rotation`, `Scale`. Возвращает `T * R * S`: масштабирование, поворот, перенос. По умолчанию все три операции тождественны. | Для корректного вращения нужен единичный `Rotation`. Нулевой масштаб допустим в расчёте и делает матрицу необратимой. Сохраняйте произвольные affine-преобразования с shear в `Mat4`. |

```cpp
#include <cassert>
#include <cmath>
#include <numbers>

#include <GraphicsEngine/math/matrix.h>
#include <GraphicsEngine/math/quaternion.h>
#include <GraphicsEngine/math/transform.h>
#include <GraphicsEngine/math/vector.h>

void PlaceModel() {
    const NMath::Quat turn = NMath::AngleAxis(std::numbers::pi_v<float> / 2.0F, {0.0F, 1.0F, 0.0F});
    const NMath::Quat rotation = NMath::Normalize(turn * NMath::Quat{});
    const NMath::Vec4 rotated = NMath::ToMatrix(rotation) * NMath::Vec4{1.0F, 0.0F, 0.0F, 0.0F};
    const NMath::Mat4 model = NMath::ComposeTransform({
            .Translation = {3.0F, 0.0F, 0.0F},
            .Rotation = rotation,
            .Scale = {2.0F, 1.0F, 1.0F},
    });
    const NMath::Vec4 world = model * NMath::Vec4{1.0F, 0.0F, 0.0F, 1.0F};
    assert(std::abs(rotated.Z + 1.0F) < 0.0001F);
    assert(std::abs(world.X - 3.0F) < 0.0001F && std::abs(world.Z + 2.0F) < 0.0001F);
}
```

## Камера и проверка входов

- `LookAt(position, target, worldUp)` возвращает матрицу вида из мировых координат. `position` и `target` — разные конечные точки, `worldUp` — конечное ненулевое направление, не параллельное линии взгляда.
- `Perspective(projection)` возвращает матрицу перспективы. Заполните `VerticalFovRadians` в диапазоне `(0, π)`, `AspectRatio` как ширину, делённую на положительную высоту, и конечные расстояния `0 < NearPlane < FarPlane`. Значение `VerticalFovRadians` по умолчанию равно нулю и требует замены перед вызовом.
- Проверяйте входы до вызова. Операции `noexcept` без диагностического результата предполагают корректные данные. Учитывайте округление `float` и сравнивайте вычисленные координаты с допуском.
- Значения можно независимо использовать в разных потоках. Доступ к одному объекту с конкурентной записью синхронизирует вызывающий код.

См. [использование камеры и преобразований в примере модели](../../samples/sample_7_model/scenario.h), [проверки соглашений координат](../../math/test/math.cpp) и [внутреннее описание Math](../../math/README.md).
