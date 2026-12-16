Voice.setOcclusion(true);
Voice.setOcclusion(false);
// @ts-expect-error The server switch requires a boolean.
Voice.setOcclusion("true");
// @ts-expect-error A call without an argument is invalid.
Voice.setOcclusion();
