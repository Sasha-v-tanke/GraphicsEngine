# Light component values

`NRenderer::DirectionalLightComponent`, `PointLightComponent`, `SpotLightComponent` and
`AreaLightComponent` are backend-independent ECS values. They contain authoring data only; they do not own
GPU resources and do not perform renderer extraction. Register their stable, declaration-only metadata with
`NRenderer::RegisterLightComponents` before freezing the application's existing `NCommon::TypeRegistry`.
The returned `MakeLightCodecSchemas()` declarations can be supplied to the existing `CodecCatalog`. Decode and
migration must remain staged: map the complete decoded `CodecRecord` to a settings candidate, call the matching
component `Create`, and publish/enqueue only when that factory succeeds.

## Mutation and validity

Default construction creates a valid value. `Create(settings)` returns `LightResult<Component>` and never
publishes a partially initialized object. `TrySet(settings)` validates the complete candidate before changing
any stored field. Spot inner/outer cone angles are one invariant; use `TrySetAngles(inner, outer)` to update the
pair. A rejected operation returns `LightValidationError` and preserves the previous value. The component's
stored fields are private; metadata contains declarations only and has no writable `PropertyBinding`.

The settings structures are value candidates, not ECS components. They may be edited freely before passing them
to `Create` or `TrySet`. ECS direct, deferred and scoped-write paths can store/copy/move valid component values,
but cannot obtain a writable reference to an internal field. Components do not add internal synchronization:
mutations and reads must follow the existing ECS access declarations and exclusive-write scope. Atomicity here
means validate-then-commit with no partial state on rejection, not lock-free concurrent mutation.

## Units and conventions

- Color is linear RGB. Each channel is finite and in [0, 1,000,000] to support HDR authoring values.
- Optional color temperature is in kelvin and, when present, is in [1,000, 40,000].
- Directional intensity is illuminance in lux (lm/m²).
- Point and spot intensity is luminous intensity in candela (cd). Their range is in metres.
- Area intensity is luminance in nits (cd/m²). Rectangle width/height are in metres. A disk uses equal width and
  height, both representing its diameter.
- Intensities and point/spot range are finite and in [0, 1,000,000,000]; zero is valid and disables the
  corresponding contribution/range without changing the component's enabled state.
- Spot inner and outer values are half-cone angles in radians, each in [0, π/2], with inner <= outer.
- Area dimensions are finite and in [0.0001, 1,000,000] metres.
- `LightLayerMask` is an opaque 64-bit authoring mask. `CastsShadows` is a contribution flag, not a promise that
  a shadow pass exists.
- Direction is not duplicated in the component. The light points along local **-Z** of its entity transform;
  transform composition and world-space direction resolution belong to the downstream extraction stage.

`Enabled` is the light's domain flag. ECS entity/component enablement and active-scene eligibility remain
separate. FEATURE-0238 owns filtering disabled or unloaded entities and producing immutable render-facing records;
FEATURE-0237 deliberately does not implement that extraction.
