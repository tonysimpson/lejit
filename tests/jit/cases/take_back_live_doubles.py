# A real instance read out of a compact instance's slot is taken back
# (le_slot_take_back) while many doubles are live in XMM registers: the
# call's path, with those registers saved and loaded around it, is longer
# than an 8-bit jump reaches. Release builds only: a checked build's slot
# check before the read stores the doubles first.


class Vec:
    def __init__(self, x, y, z, w):
        self.x = x
        self.y = y
        self.z = z
        self.w = w

    def scale(self, f):
        return Vec(f * self.x, f * self.y, f * self.z, f * self.w)


class Pt:
    def __init__(self, x, y, z, w):
        self.x = x
        self.y = y
        self.z = z
        self.w = w

    def __add__(self, other):
        return Pt(self.x + other.x, self.y + other.y, self.z + other.z,
                  self.w + other.w)


class Ray:
    def __init__(self, point, vector):
        self.point = point
        self.vector = vector

    def at(self, t):
        # the scaled vector's four doubles and three sums are live as the
        # point's last slot is read
        return self.point + self.vector.scale(t)


def rays(n):
    out = []
    for i in range(n):
        ray = Ray(Pt(0, 1.8, 10, 3), Vec(1 + i * 0.01, 1.2, -20.0, 0.5))
        p = ray.at(0.5 + i)
        out.append((p.x, p.y, p.z, p.w))
    return out


CASES = [
    ('rays', "[(4,)]", {}),
]
