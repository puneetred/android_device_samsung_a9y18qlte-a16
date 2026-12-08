namespace android {
class String8 {
public:
    enum StaticLinkage { kEmptyString };
    String8();
    explicit String8(StaticLinkage);
};
String8::String8(StaticLinkage) {
    new (this) String8();
}
}
